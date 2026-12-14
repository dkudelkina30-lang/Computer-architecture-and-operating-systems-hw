//-------------------------------------------------------------------------
//  UDP-сервер сборочной линии
//-------------------------------------------------------------------------
//  Один цикл poll() обслуживает все адреса клиентов. Модель меняется
//  только здесь. Пока один участник выполняет работу, остальные могут
//  получать задания, присылать результаты и подключаться к серверу.
//  По UDP сообщения могут теряться и приходить повторно, поэтому обмен
//  идёт через link.c: с номерами, подтверждениями и повторами.
//-------------------------------------------------------------------------

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "link.h"
#include "log.h"
#include "model.h"
#include "net.h"

#define WATCH_SLOT (R_COUNT * MAX_MACHINES)
#define MAX_PEER (1 + MAX_MACHINES + 3 * MAX_ACTORS + MAX_WATCH + 16)

enum
{
    WAIT,
    WORK,
    PUT
}; // ждёт задания, выполняет, ждёт места на выходе

typedef struct Peer
{                      // собеседник по UDP
    int used;          // 1 - запись занята
    int slot;          // участник, -1 пока роль не определена
    int local;         // 1 - адрес 127.x.x.x
    long opened, last; // когда появился, когда был последний пакет
    long beat;         // когда отправляли проверку связи
    long closing;      // 0 - работает, иначе когда перестать ждать
    Link link;         // надёжная передача сообщений
} Peer;

typedef struct Client
{
    Peer *peer;
    int stage, banned, seen;
    long due, remaining, missing; // момент окончания, остаток работы, момент разрыва
} Client;

static Line line;
static Peer peers[MAX_PEER];
static Client clients[WATCH_SLOT + MAX_WATCH];
static int workers[1 + MAX_MACHINES + 3 * MAX_ACTORS], n_workers;
static Peer *source, *only; // локальные события участника / параметры и снимок одному наблюдателю
static int net_fd = -1, log_fd = -1, quiet, loss_percent;
static unsigned long rnd = 1; // свой датчик для имитации потерь, чтобы не менять модель
static long wait_ms = 15000;
static volatile sig_atomic_t interrupted;
static const char *roles[] = {"warehouse", "machine", "inspector", "robot", "station", "observer"};

static void on_signal(int sig) { interrupted = sig; }

static void usage(const char *name)
{
    dprintf(1, "Использование: %s IP порт [-c файл] [-s seed] [-d мс] [-l журнал|-] [-q] [-t лимит] [-w секунды] [-x потери] [-L]\n", name);
}

// Строки добавляются в очередь, а не посылаются из операций над линией.
static void send_text(Peer *p, const char *text)
{
    if (!p || p->closing)
        return;
    if (link_push(&p->link, text) < 0)
        p->link.lost = 1; // клиент не успевает читать, считаем связь потерянной
}

static void output(const char *text, int is_event)
{
    if (!only)
    {
        if (log_fd >= 0)
            dprintf(log_fd, "%s%s", text, is_event ? "\n" : "");
        if (!is_event || (!source && !quiet))
            dprintf(1, "%s%s", text, is_event ? "\n" : "");
    }

    // Каждый INFO - отдельное сообщение, даже в многострочном итоге.
    for (const char *idx = text; *idx;)
    {
        size_t n = strcspn(idx, "\n");
        char msg[NET_LINE];
        snprintf(msg, sizeof msg, "INFO %.*s", (int)n, idx);

        if (only)
            send_text(only, msg);
        else
        {
            if (source)
                send_text(source, msg);
            for (int idx_watch = 0; idx_watch < MAX_WATCH; idx_watch++)
                send_text(clients[WATCH_SLOT + idx_watch].peer, msg);
        }

        idx += n + (idx[n] == '\n');
    }
}

static void config_line(const char *text)
{
    if (only)
        output(text, 0);
    else
    {
        if (!quiet)
            dprintf(1, "%s\n", text);
        if (log_fd >= 0)
            dprintf(log_fd, "%s\n", text);
    }
}

// Освободить адрес собеседника, не меняя состояние участника.
static void peer_release(Peer *p)
{
    if (p->slot >= 0 && clients[p->slot].peer == p)
        clients[p->slot].peer = NULL;
    p->slot = -1;
    p->used = 0;
}

static void detach(Peer *c)
{
    int slot = c->slot;

    if (slot < 0)
        return;

    Client *w = &clients[slot];
    c->slot = -1;
    w->peer = NULL;

    if (slot >= WATCH_SLOT)
    {
        if (!L->stop)
            dprintf(2, "UDP: наблюдатель %d отключился\n", slot - WATCH_SLOT);
        return;
    }

    L->alive--;
    if (!L->stop)
    {
        w->missing = clock_ms();

        if (w->stage == WORK)
            w->remaining = w->due > w->missing ? w->due - w->missing : 0;

        event("СИСТЕМА", actor_name(slot / MAX_MACHINES, slot % MAX_MACHINES),
              "участник отключился (%d из %d), состояние сохранено", L->alive, L->expected);
    }
}

static void drop_peer(Peer *p)
{
    detach(p);
    peer_release(p);
}

static void finish(Peer *c, int code, const char *reason)
{
    char msg[NET_LINE];

    if (reason)
    {
        snprintf(msg, sizeof msg, "STOP %d %s", code, reason);
    }
    else
    {
        snprintf(msg, sizeof msg, "STOP %d", code);
    }

    send_text(c, msg);
    c->closing = clock_ms() + 1000;
}

static void start_work(Client *w, long ms)
{
    char msg[64];
    w->stage = WORK;
    w->due = clock_ms() + ms;
    snprintf(msg, sizeof msg, "WORK %ld", ms);
    send_text(w->peer, msg);
}

// Готовность определяется состоянием накопителей, а не частым опросом.
static int assign(int slot)
{
    static const int take_op[] = {OP_W_RELEASE, OP_M_TAKE, OP_I_TAKE, OP_R_TAKE, OP_S_TAKE};
    int role = slot / MAX_MACHINES, who = slot % MAX_MACHINES;
    Client *w = &clients[slot];

    if (!w->peer || w->stage == WORK)
    {
        return 0;
    }

    source = w->peer;
    int changed = 0;

    if (w->stage == PUT)
    {
        Store *out = role == R_MACHINE ? &L->mach[who].out : &L->qc_out;
        if (store_room(out))
        {
            line_op(role == R_MACHINE ? OP_M_RESUME : OP_I_PUT, who);
            w->stage = WAIT;
            changed = 1;
        }
    }
    if (w->stage == WAIT)
    {
        int r = line_op(take_op[role], who);
        if (r > 0)
        {
            int durations[] = {L->cfg.release_interval, r, L->cfg.inspect_time,
                               L->cfg.transport_time, L->cfg.assembly_time};
            start_work(w, (long)durations[role] * L->tick_ms);
            changed = 1;
        }
    }

    source = NULL;
    return changed;
}

static void complete(Peer *c)
{
    static const int done_op[] = {OP_W_RELEASE, OP_M_DONE, OP_I_DECIDE, OP_R_DELIVER, OP_S_DONE};
    int slot = c->slot, role = slot / MAX_MACHINES;
    Client *w = &clients[slot];

    if (w->stage != WORK)
    {
        detach(c);
        finish(c, 1, "Нет незавершённой работы");
        return;
    }

    source = c;
    int r = line_op(done_op[role], slot % MAX_MACHINES);
    source = NULL;
    w->stage = (role == R_MACHINE && r == 0) || (role == R_INSPECTOR && r == 2) ? PUT : WAIT;

    if (role == R_WAREHOUSE && r > 0)
    {
        start_work(w, (long)L->cfg.release_interval * L->tick_ms);
    }
}

static int client_slot(const char *name, const char *text)
{
    int who = (int)number(text, 0, MAX_MACHINES - 1);

    for (int idx = 0; who >= 0 && idx <= R_COUNT; idx++)
    {
        int count = idx == R_COUNT ? MAX_WATCH : line_expected(idx);
        if (strcmp(name, roles[idx]) == 0 && who < count)
        {
            return idx * MAX_MACHINES + who;
        }
    }
    return -1;
}

static void join(Peer *c, int slot)
{
    Client *w = &clients[slot];

    if (w->banned)
    {
        finish(c, 1, "Подключение запрещено оператором");
        return;
    }
    if (w->peer && w->peer != c)
        peer_release(w->peer); // тот же участник пришёл с другого адреса

    int again = w->seen;
    w->seen = 1;
    w->peer = c;
    c->slot = slot;

    if (slot >= WATCH_SLOT)
    {
        dprintf(2, "UDP: наблюдатель %d %s\n", slot - WATCH_SLOT,
                again ? "подключился повторно" : "подключился");
        only = c;
        config_print(&L->cfg, config_line);
        if (again || L->alive || L->started)
            print_status();
        only = NULL;
    }
    else
    {
        L->alive++;
        source = c;
        event("СИСТЕМА", actor_name(slot / MAX_MACHINES, slot % MAX_MACHINES), "%s (%d из %d)",
              again ? "участник подключился повторно" : "процесс подключился", L->alive, L->expected);
        source = NULL;
        if (w->stage == WORK)
        {
            start_work(w, w->remaining);
        }
    }
}

static void list_one(Peer *c, int slot)
{
    Client *w = &clients[slot];
    char msg[128];
    snprintf(msg, sizeof msg, "INFO %s %d: %s", roles[slot / MAX_MACHINES], slot % MAX_MACHINES,
             w->banned ? "запрещён" : w->peer ? "подключён"
                                              : "не подключён");
    send_text(c, msg);
}

static void command(Peer *c, const char *op, int slot)
{
    if (!c->local)
    {
        finish(c, 1, "Управление доступно с 127.0.0.1 на компьютере сервера");
        return;
    }
    if (strcmp(op, "LIST") == 0)
    {
        for (int idx = 0; idx < n_workers; idx++)
            list_one(c, workers[idx]);
        for (int idx = WATCH_SLOT; idx < WATCH_SLOT + MAX_WATCH; idx++)
        {
            if (clients[idx].seen || clients[idx].banned)
                list_one(c, idx);
        }
    }
    else
    {
        Client *w = &clients[slot];
        w->banned = strcmp(op, "DROP") == 0;
        if (w->banned && w->peer)
        {
            Peer *gone = w->peer;
            detach(gone);
            finish(gone, 0, "Клиент отключён оператором");
        }
        list_one(c, slot);
    }

    finish(c, 0, "Команда выполнена");
}

static void request(Peer *c, const char *msg)
{
    if (c->slot >= 0)
    {
        if (c->slot < WATCH_SLOT && strcmp(msg, "DONE") == 0)
            complete(c);
        else
        {
            detach(c);
            finish(c, 1, "Неизвестный запрос клиента");
        }
        return;
    }

    char op[16], role[24], who[24], extra[2];
    int n = sscanf(msg, "%15s %23s %23s %1s", op, role, who, extra);
    int slot = n == 3 ? client_slot(role, who) : -1;

    if (n == 2 && strcmp(op, "WATCH") == 0 && (slot = client_slot("observer", role)) >= 0)
        join(c, slot);
    else if (slot >= 0 && slot < WATCH_SLOT && strcmp(op, "WORKER") == 0)
        join(c, slot);
    else if (n == 1 && strcmp(op, "LIST") == 0)
        command(c, op, -1);
    else if (slot >= 0 && (strcmp(op, "DROP") == 0 || strcmp(op, "ALLOW") == 0))
        command(c, op, slot);
    else
        finish(c, 1, "Неизвестная команда, роль или номер клиента");
}

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static Peer *peer_find(const struct sockaddr_in *addr)
{
    for (int idx = 0; idx < MAX_PEER; idx++)
    {
        if (peers[idx].used && same_addr(&peers[idx].link.peer, addr))
            return &peers[idx];
    }

    return NULL;
}

static Peer *peer_new(const struct sockaddr_in *addr)
{
    for (int idx = 0; idx < MAX_PEER; idx++)
    {
        Peer *p = &peers[idx];
        if (p->used)
            continue;
        memset(p, 0, sizeof *p);
        link_init(&p->link, net_fd);
        link_peer(&p->link, addr);
        p->used = 1;
        p->slot = -1;
        p->local = (ntohl(addr->sin_addr.s_addr) >> 24) == 127;
        p->opened = p->last = p->beat = clock_ms();
        return p;
    }

    return NULL;
}

// 1 - сымитировать потерю пакета
static int lose_datagram(void)
{
    if (!loss_percent)
        return 0;

    rnd = rnd * 1103515245UL + 12345UL;
    return (long)((rnd >> 16) % 100) < loss_percent;
}

static void receive(const struct sockaddr_in *from, const char *text)
{
    if (lose_datagram())
        return;
    Peer *p = peer_find(from);
    if (!p && !(p = peer_new(from)))
        return;
    p->last = clock_ms();
    if (link_recv(&p->link, from, text) == 1 && !L->stop)
        request(p, p->link.msg);
}

// Отправить всё, что ждёт подтверждения, и убрать завершённых клиентов.
static void service(long now)
{
    for (int idx = 0; idx < MAX_PEER; idx++)
    {
        Peer *p = &peers[idx];
        if (!p->used)
            continue;
        if (link_flush(&p->link, now) < 0)
        {
            drop_peer(p);
            continue;
        }
        if (p->closing)
        {
            if (now >= p->closing || (!p->link.len && !p->link.sent))
                drop_peer(p);
        }
        else if (p->slot < 0 && now - p->opened > 2000)
            peer_release(p); // запрос без продолжения
        else if (p->slot >= 0 && !p->link.len && !p->link.sent && now - p->beat >= 500)
        {
            p->beat = now;
            send_text(p, "PING"); // проверка, что собеседник жив
        }
    }
}

static int network(void)
{
    struct pollfd p = {net_fd, POLLIN, 0};
    if (poll(&p, 1, 20) < 0)
        return errno == EINTR ? 1 : -1;
    if (p.revents & POLLIN)
    {
        for (;;)
        {
            struct sockaddr_in from;
            char text[NET_LINE];
            if (net_recvfrom(net_fd, &from, text) <= 0)
                break;
            receive(&from, text);
        }
    }

    service(clock_ms());
    int alive = 0;

    for (int idx = 0; idx < MAX_PEER; idx++)
    {
        alive += peers[idx].used;
    }
    return alive;
}

static void progress(long opened)
{
    if (interrupted)
    {
        L->signal_no = interrupted;
        event("СИСТЕМА", "Линия", "получен сигнал %s - остановка", interrupted == SIGINT ? "SIGINT" : "SIGTERM");
        stop_all(END_SIGNAL, interrupted == SIGINT ? "получен сигнал SIGINT (Ctrl+C)" : "получен сигнал SIGTERM");
        return;
    }
    long now = clock_ms();
    if (!L->started)
    {
        if (L->alive == L->expected)
        {
            line_start();
            start_work(&clients[0], (long)L->cfg.release_interval * L->tick_ms);
        }
        else if (now - opened >= wait_ms)
            stop_all(END_IMPOSSIBLE, "не все участники подключились до начала работы");
        return;
    }
    if (now_t() >= L->cfg.max_time)
    {
        stop_all(END_TIMEOUT, "достигнут лимит модельного времени");
        return;
    }
    for (int idx = 0; idx < n_workers; idx++)
    {
        Client *w = &clients[workers[idx]];
        if (w->peer && w->stage == WORK && !w->peer->link.sent && now - w->due >= wait_ms)
        {
            Peer *late = w->peer;
            detach(late);
            finish(late, 1, "Сервер не дождался ответа участника");
        }
        if (!w->peer && now - w->missing >= wait_ms)
        {
            stop_all(END_IMPOSSIBLE, "участник не переподключился вовремя");
            return;
        }
    }

    // Если на этом обходе кто-то освободил место, следующий обход
    // проверит тех, кто смотрел на него раньше.
    int changed;
    do
    {
        changed = 0;
        for (int idx = 0; idx < n_workers; idx++)
            changed |= assign(workers[idx]);
    } while (changed);

    if (L->alive != L->expected)
        return; // ждём отсутствующего участника
    for (int idx = 0; idx < n_workers; idx++)
    {
        if (clients[workers[idx]].stage == WORK)
            return;
    }
    diagnose();
    stop_all(L->end, L->why);
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        usage(argv[0]);
        return argc == 2 && strcmp(argv[1], "-h") == 0 ? 0 : 1;
    }
    struct sockaddr_in addr;
    if (net_addr(&addr, argv[1], argv[2]) < 0)
        return 1;
    const char *cfg_path = NULL, *log_path = "line.log";
    long seed = -1, tick = 50, limit = 0;
    int list = 0, opt;

    while ((opt = getopt(argc - 2, argv + 2, "c:s:d:l:qt:w:x:Lh")) != -1)
    {
        long value;
        switch (opt)
        {
        case 'c':
            cfg_path = optarg;
            continue;
        case 'l':
            log_path = strcmp(optarg, "-") ? optarg : NULL;
            continue;
        case 'L':
            list = 1;
            continue;
        case 'q':
            quiet = 1;
            continue;
        case 'h':
            usage(argv[0]);
            return 0;
        case 'x':
            value = number(optarg, 0, 99);
            if (value < 0)
            {
                dprintf(2, "Некорректное значение параметра -%c: '%s'\n", opt, optarg);
                return 1;
            }
            loss_percent = (int)value;
            continue;
        case 's':
        case 'd':
        case 't':
        case 'w':
            value = number(optarg, opt == 's' ? 0 : 1,
                           opt == 'd' ? 1000 : opt == 'w' ? 300
                                                          : INT_MAX);
            if (value < 0)
            {
                dprintf(2, "Некорректное значение параметра -%c: '%s'\n", opt, optarg);
                return 1;
            }
            if (opt == 's')
                seed = value;
            if (opt == 'd')
                tick = value;
            if (opt == 't')
                limit = value;
            if (opt == 'w')
                wait_ms = value * 1000;
            break;
        default:
            return 1;
        }
    }

    if (optind != argc - 2)
    {
        usage(argv[0]);
        return 1;
    }

    Config cfg;
    char err[300] = "не удалось прочитать конфигурацию";

    if (config_load(&cfg, cfg_path, err, sizeof err) < 0)
    {
        dprintf(2, "Ошибка конфигурации: %s\n", err);
        return 1;
    }
    if (seed >= 0)
        cfg.seed = seed;
    if (cfg.seed < 0)
        cfg.seed = (long)time(NULL) % 1000000;
    if (limit)
        cfg.max_time = limit;

    int code = config_check(&cfg, err, sizeof err);
    long raw = 0;

    for (int idx = 0; idx < cfg.n_pt; idx++)
    {
        raw += cfg.pt[idx].raw;
    }
    if (!code && raw > MAX_PARTS)
    {
        snprintf(err, sizeof err, "заготовок всего больше %d", MAX_PARTS);
        code = 1;
    }
    if (code)
    {
        config_print(&cfg, config_line);
        dprintf(2, "%s: %s\n", code == 1 ? "Ошибка в данных" : "Производство невозможно", err);
        return code;
    }

    line_init(&line, &cfg, (int)tick);

    for (int idx = 0; idx < R_COUNT; idx++)
    {
        for (int idx_actor = 0; idx_actor < line_expected(idx); idx_actor++)
        {
            workers[n_workers++] = idx * MAX_MACHINES + idx_actor;
            if (list)
                dprintf(1, "%s %d\n", roles[idx], idx_actor);
        }
    }
    if (list)
        return 0;

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    net_fd = net_open(&addr);

    if (net_fd < 0)
    {
        perror("UDP-сервер");
        return 1;
    }
    if (log_path && (log_fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
    {
        perror(log_path);
        close(net_fd);
        return 1;
    }

    log_init(L->tick_ms, &L->start_clock, &L->events, output);
    config_print(&cfg, config_line);
    dprintf(1, "Сервер слушает %s:%s по UDP. Ожидаются участники (%d).\n", argv[1], argv[2], L->expected);
    long opened = clock_ms();

    while (!L->stop)
    {
        if (network() < 0)
            stop_all(END_IMPOSSIBLE, "ошибка poll");
        if (!L->stop)
            progress(opened);
    }

    check_final();
    code = exit_code();

    // Сначала завершаем участие рабочих процессов, затем показываем итоги.
    for (int idx = 0; idx < n_workers; idx++)
    {
        int slot = workers[idx];
        Peer *c = clients[slot].peer;
        if (c && !c->closing)
        {
            source = c;
            event("СИСТЕМА", actor_name(slot / MAX_MACHINES, slot % MAX_MACHINES), "процесс завершился");
            source = NULL;
            finish(c, code, L->why);
        }
    }

    report();
    for (int idx = 0; idx < MAX_PEER; idx++)
    {
        Peer *c = &peers[idx];
        if (c->used && !c->closing)
            finish(c, code, c->slot >= WATCH_SLOT ? NULL : L->why);
    }
    
    // Доставляем последние сообщения и подтверждения, потом закрываем сокет.
    while (network() > 0)
    {
    }
    close(net_fd);
    if (log_fd >= 0)
        close(log_fd);
    return code;
}

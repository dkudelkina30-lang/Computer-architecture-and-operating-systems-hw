//-------------------------------------------------------------------------
//  общий цикл клиента: участник, наблюдатель и пульт
//-------------------------------------------------------------------------
//  Клиент держит с сервером надёжный канал: подтверждает принятые
//  сообщения и повторяет свои, пока не получит подтверждение.
//-------------------------------------------------------------------------

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "client.h"
#include "link.h"
#include "log.h"
#include "net.h"

int client_run(const char *ip, const char *port, const char *hello, int worker)
{
    struct sockaddr_in addr;

    if (net_addr(&addr, ip, port) < 0)
    {
        return 1;
    }

    int fd = net_open(NULL);

    if (fd < 0)
    {
        return 1;
    }

    Link link;
    link_init(&link, fd);
    link_peer(&link, &addr);

    if (link_push(&link, hello) < 0)
    {
        close(fd);
        return 1;
    }

    long due = -1;           // когда закончится текущая работа участника
    long heard = clock_ms(); // когда пришёл последний пакет от сервера

    for (;;)
    {
        long now = clock_ms();

        if (now - heard > 3000 || link_flush(&link, now) < 0)
            break; // сервер молчит или не подтверждает сообщения
        // Ждём сообщение или конец работы: что наступит раньше.

        long left = due < 0 ? LINK_RTO : due - now;
        struct pollfd p = {fd, POLLIN, 0};
        int r = poll(&p, 1, left < 0 ? 0 : left > LINK_RTO ? LINK_RTO
                                                           : (int)left);
        if (r < 0 && errno == EINTR)
        {
            continue;
        }
        if (r < 0)
        {
            break;
        }
        if (r > 0)
        {
            struct sockaddr_in from;
            char text[NET_LINE];

            if (net_recvfrom(fd, &from, text) < 0)
                continue;

            heard = clock_ms();
            int got = link_recv(&link, &from, text);

            if (got < 0)
                continue; // чужая или испорченная датаграмма

            if (got == 1)
            {
                if (strncmp(link.msg, "INFO ", 5) == 0)
                {
                    dprintf(1, "%s\n", link.msg + 5);
                }
                else if (worker && due < 0 && strncmp(link.msg, "WORK ", 5) == 0)
                {
                    long ms = number(link.msg + 5, 0, LONG_MAX - clock_ms());
                    if (ms < 0)
                        break;
                    due = clock_ms() + ms;
                }
                else if (strncmp(link.msg, "STOP ", 5) == 0)
                {
                    char *reason = strchr(link.msg + 5, ' ');

                    if (reason)
                    {
                        *reason++ = '\0';
                    }

                    int code = (int)number(link.msg + 5, 0, 255);

                    if (code < 0)
                        break;
                    if (reason)
                    {
                        dprintf(1, "Завершение: %s (код %d)\n", reason, code);
                    }

                    close(fd);
                    return code;
                }
            }
        }
        if (due >= 0 && clock_ms() >= due)
        {
            if (link_push(&link, "DONE") < 0)
                break;
            due = -1;
        }
    }
    
    dprintf(2, "Связь с сервером потеряна\n");
    close(fd);
    return 1;
}

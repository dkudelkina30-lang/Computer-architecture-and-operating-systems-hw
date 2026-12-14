//-------------------------------------------------------------------------
//  надёжная передача сообщений по UDP
//-------------------------------------------------------------------------
//  UDP не гарантирует доставку и порядок, поэтому обмен построен так:
//    - у каждого сообщения свой номер, он идёт в датаграмме перед текстом;
//    - получатель отвечает "A <номер>" и не выполняет повтор дважды;
//    - отправитель ждёт подтверждение и повторяет строку по таймеру.
//-------------------------------------------------------------------------

#include <stdio.h>
#include <string.h>
#include "link.h"

// Один и тот же ли адрес: сравнение нужно, чтобы принять датаграмму
// только от своего собеседника.
static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

void link_init(Link *l, int fd)
{
    memset(l, 0, sizeof *l);
    l->fd = fd;
}

void link_peer(Link *l, const struct sockaddr_in *addr)
{
    l->peer = *addr;
    l->has_peer = 1;
}

// Длина первой строки очереди (строки разделены переводом строки)
static int first_len(const Link *l)
{
    const char *end = memchr(l->buf, '\n', (size_t)l->len);
    return (int)(end - l->buf);
}

static void send_ack(Link *l, unsigned seq)
{
    char text[32];
    snprintf(text, sizeof text, "A %u", seq);
    net_sendto(l->fd, &l->peer, text);
}

// Отправить первую строку очереди с уже назначенным номером
static void send_first(Link *l)
{
    char text[NET_LINE];
    int len = first_len(l);
    int n = snprintf(text, sizeof text, "D %u ", l->out_seq);
    if (n + len >= (int)sizeof text)
        return;
    memcpy(text + n, l->buf, (size_t)len);
    text[n + len] = '\0';
    net_sendto(l->fd, &l->peer, text);
}

// Убрать подтверждённую строку из очереди
static void drop_first(Link *l)
{
    int len = first_len(l) + 1;
    l->len -= len;
    memmove(l->buf, l->buf + len, (size_t)l->len);
}

int link_push(Link *l, const char *text)
{
    int n = (int)strlen(text);
    if (n > NET_LINE - 32 || l->len + n + 1 > LINK_BUF)
        return -1;
    memcpy(l->buf + l->len, text, (size_t)n);
    l->len += n;
    l->buf[l->len++] = '\n';
    return 0;
}

int link_flush(Link *l, long now)
{
    if (l->lost)
        return -1;
    if (l->sent)
    { // строка отправлена, ждём подтверждение
        if (now < l->due)
            return 0;
        if (l->tries >= LINK_TRIES)
        {
            l->lost = 1;
            return -1;
        }
        l->tries++;
        l->due = now + LINK_RTO;
        send_first(l);
        return 0;
    }
    if (l->len > 0)
    { // начинаем отправку следующей строки
        l->out_seq++;
        l->sent = 1;
        l->tries = 0;
        l->due = now + LINK_RTO;
        send_first(l);
    }
    return 0;
}

int link_recv(Link *l, const struct sockaddr_in *from, const char *text)
{
    unsigned seq;
    char kind;
    int pos = 0;

    if (!l->has_peer || !same_addr(from, &l->peer))
        return -1; // датаграмма не от нашего собеседника
    if (sscanf(text, "%c %u%n", &kind, &seq, &pos) != 2)
        return -1;
    if (kind == 'A')
    {
        if (l->sent && seq == l->out_seq)
        { // наша строка доставлена
            drop_first(l);
            l->sent = 0;
            l->tries = 0;
            return 2;
        }
        return 0;
    }
    if (kind != 'D')
        return -1;
    if (seq == l->in_seq)
    { // повтор уже выполненного сообщения
        send_ack(l, seq);
        return 0;
    }
    if (seq != l->in_seq + 1)
        return -1; // такого номера ещё быть не может

    const char *msg = text + pos;

    while (*msg == ' ')
        msg++;
    if (!*msg || strlen(msg) >= sizeof l->msg)
        return -1;
        
    l->in_seq = seq;
    snprintf(l->msg, sizeof l->msg, "%s", msg);
    send_ack(l, seq);
    return 1;
}

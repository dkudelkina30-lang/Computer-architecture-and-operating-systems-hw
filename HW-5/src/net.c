//-------------------------------------------------------------------------
//  адрес, UDP-сокет и приём датаграмм
//-------------------------------------------------------------------------

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "net.h"

long number(const char *s, long min, long max)
{
    char *end;
    errno = 0;
    long n = strtol(s, &end, 10);
    return *s && !*end && !errno && n >= min && n <= max ? n : -1;
}

int net_addr(struct sockaddr_in *addr, const char *ip, const char *port)
{
    long n = number(port, 1, 65535);
    *addr = (struct sockaddr_in){0};
    addr->sin_family = AF_INET;
    
    if (n < 0 || inet_pton(AF_INET, ip, &addr->sin_addr) != 1)
    {
        dprintf(2, "Некорректный IPv4-адрес или порт: %s %s\n", ip, port);
        return -1;
    }

    addr->sin_port = htons((unsigned short)n);
    return 0;
}

int net_open(const struct sockaddr_in *addr)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (fd < 0)
    {
        perror("socket");
        return -1;
    }
    if (addr)
    {
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        if (bind(fd, (const struct sockaddr *)addr, sizeof *addr) < 0)
        {
            perror("bind");
            close(fd);
            return -1;
        }
    }

    return fd;
}

int net_sendto(int fd, const struct sockaddr_in *to, const char *text)
{
    size_t size = strlen(text);
    ssize_t n = sendto(fd, text, size, 0, (const struct sockaddr *)to, sizeof *to);
    return n == (ssize_t)size ? 0 : -1;
}

int net_recvfrom(int fd, struct sockaddr_in *from, char *text)
{
    socklen_t len = sizeof *from;
    ssize_t n = recvfrom(fd, text, NET_LINE - 1, MSG_DONTWAIT, (struct sockaddr *)from, &len);

    if (n < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    if (n == 0 || memchr(text, '\0', (size_t)n))
        return -1; // пустая датаграмма или посторонние данные
        
    text[n] = '\0';
    return (int)n;
}

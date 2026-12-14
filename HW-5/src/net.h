#ifndef NET_H
#define NET_H
//-------------------------------------------------------------------------
//  UDP: одно сообщение - одна датаграмма
//-------------------------------------------------------------------------

#include <netinet/in.h>

#define NET_LINE 2048
#define MAX_WATCH 16

int net_addr(struct sockaddr_in *addr, const char *ip, const char *port);
int net_open(const struct sockaddr_in *addr); // сокет; для сервера - с привязкой к адресу
int net_sendto(int fd, const struct sockaddr_in *to, const char *text);
int net_recvfrom(int fd, struct sockaddr_in *from, char *text); // 1 - датаграмма, 0 - нет данных, -1 - ошибка
long number(const char *s, long min, long max);

#endif

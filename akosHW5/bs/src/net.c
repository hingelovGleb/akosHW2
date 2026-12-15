#define _POSIX_C_SOURCE 200809L
#include "game.h"
#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

long long Now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

const char* ResultName(Kind kind) {
    return kind == MISS ? "мимо" : kind == HIT ? "ПОПАЛ" : kind == SUNK ? "УБИЛ" : "повтор";
}

int OpenConnection(int server) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET; addr.sin_port = htons(net_port);
    if (inet_pton(AF_INET, net_ip, &addr.sin_addr) != 1) { close(fd); return -1; }
    if (server ? bind(fd, (struct sockaddr*)&addr, sizeof(addr)) :
        connect(fd, (struct sockaddr*)&addr, sizeof(addr))) { close(fd); return -1; }
    return fd;
}

// Один пакет соответствует одной датаграмме. Числа в сетевом порядке.
int SendPacket(int fd, const struct sockaddr_in* addr, int type, uint32_t seq, const void* buf, size_t n) {
    if (n > MAXDATA) return -1;
    Packet p = {htonl(type), htonl(seq), htonl(n), {0}};
    if (n) memcpy(p.data, buf, n);
    ssize_t k = sendto(fd, &p, 12 + n, MSG_DONTWAIT,
        (const struct sockaddr*)addr, addr ? sizeof(*addr) : 0);
    return k == (ssize_t)(12 + n) ? 0 : -1;
}

int ReadPacket(int fd, struct sockaddr_in* addr, Packet* p) {
    socklen_t len = sizeof(struct sockaddr_in);
    ssize_t n = recvfrom(fd, p, sizeof(*p), MSG_DONTWAIT | MSG_TRUNC,
        (struct sockaddr*)addr, addr ? &len : NULL);
    if (n < 12 || n > (ssize_t)sizeof(*p)) return -1;
    p->type = ntohl(p->type); p->seq = ntohl(p->seq); p->len = ntohl(p->len);
    return p->len <= MAXDATA && n == (ssize_t)(12 + p->len) ? 0 : -1;
}

static int client_fd = -1, role, stopped, connected, failed;
static long long last_hello, last_server;

static void Text(const Packet* p) {
    size_t pos = 0;
    while (pos < p->len) {
        ssize_t n = write(1, p->data + pos, p->len - pos);
        if (n <= 0) break;
        pos += n;
    }
}

// HELLO одновременно регистрирует клиента и проверяет связь с сервером.
static int ServiceClient(int timeout, Packet* p) {
    long long now = Now();
    if (now - last_hello >= HEARTBEAT) {
        SendPacket(client_fd, NULL, HELLO, role, NULL, 0);
        last_hello = now;
    }
    struct pollfd pf = {client_fd, POLLIN, 0};
    if (poll(&pf, 1, timeout) > 0 && !ReadPacket(client_fd, NULL, p)) {
        last_server = Now();
        if (p->type == STOP) {
            Text(p); stopped = 1;
        } else if (p->type == ACK) {
            if (!connected) { Text(p); connected = 1; }
        } else return 1;
    }
    if (Now() - last_server > 3 * TIMEOUT) {
        dprintf(2, "Сервер не отвечает\n"); stopped = failed = 1;
    }
    return 0;
}

// В режиме human проверяем сеть и во время ожидания ввода с клавиатуры.
int ModelStopped(void) {
    if (client_fd >= 0 && !g_stop && !stopped) {
        Packet p;
        ServiceClient(0, &p);
    }
    return g_stop || stopped;
}

static int StartClient(int id) {
    client_fd = OpenConnection(0);
    if (client_fd < 0) { perror("socket"); return -1; }
    role = id; last_server = Now(); last_hello = last_server - HEARTBEAT;
    return 0;
}

static int CloseClient(void) {
    for (int i = 0; i < 3; i++) SendPacket(client_fd, NULL, BYE, role, NULL, 0);
    close(client_fd); client_fd = -1;
    return g_stop ? 128 + g_stop : failed ? 2 : 0;
}

int ConnectPlayer(int id) {
    if (StartClient(id)) return 2;
    uint32_t turn = 0, xy[2] = {0};
    int pending = 0;
    long long last_shot = 0;
    while (!g_stop && !stopped) {
        Packet p;
        if (ServiceClient(50, &p)) {
            if (p.type == TURN && p.len == sizeof(Turn) && p.seq > turn && !pending) {
                Turn t; memcpy(&t, p.data, sizeof(t));
                Player player = {0};
                player.width = ntohl(t.width); player.height = ntohl(t.height);
                player.touch = ntohl(t.touch); player.repeat = ntohl(t.repeat);
                if (player.width < 1 || player.width > MAXN || player.height < 1 || player.height > MAXN) continue;
                memcpy(player.strat, t.strat, 8); player.strat[7] = 0;
                player.rng = ((uint64_t)ntohl(t.rng_hi) << 32) | ntohl(t.rng_lo);
                for (int y = 0; y < MAXN; y++) for (int x = 0; x < MAXN; x++)
                    player.known[y][x] = t.known[y][x];
                int x, y;
                if (PlayerChoose(&player, &x, &y)) break;
                if (stopped || g_stop) break;
                turn = p.seq; xy[0] = htonl(x); xy[1] = htonl(y);
                pending = 1; last_shot = 0;
            } else if (p.type == REPLY && pending && p.seq == turn) {
                Text(&p); pending = 0;
            }
        }
        // Повторяем тот же выстрел до получения ответа, а не выбираем новый.
        if (pending && !stopped && Now() - last_shot >= HEARTBEAT) {
            SendPacket(client_fd, NULL, SHOT, turn, xy, sizeof(xy));
            last_shot = Now();
        }
    }
    dprintf(1, "Игрок %d завершил работу\n", id);
    return CloseClient();
}

int ConnectObserver(void) {
    if (StartClient(2)) return 2;
    while (!g_stop && !stopped) {
        Packet p;
        if (ServiceClient(100, &p) && p.type == EVENT) Text(&p);
    }
    return CloseClient();
}

int ConnectControl(int on, int id) {
    int fd = OpenConnection(0);
    if (fd < 0) { perror("socket"); return 2; }
    long long end = Now() + TIMEOUT;
    int code = 2;
    while (!g_stop && Now() < end) {
        SendPacket(fd, NULL, on ? ON : OFF, id, NULL, 0);
        struct pollfd pf = {fd, POLLIN, 0}; Packet p;
        if (poll(&pf, 1, HEARTBEAT) > 0 && !ReadPacket(fd, NULL, &p) && p.type == ACK) {
            Text(&p); code = 0; break;
        }
    }
    if (code) dprintf(2, "Сервер не подтвердил команду\n");
    close(fd);
    return code;
}

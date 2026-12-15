#define _POSIX_C_SOURCE 200809L
#include "game.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    int active;
    struct sockaddr_in addr;
    long long last;
} Peer;

static int listener, log_fd = -1;
static Peer players[2], observers[MAXOBS];
static int blocked[3];
static Player saved[2];
static Board boards[2];
static uint32_t turn;
static uint32_t replied[2];
static char replies[2][128];
static int waiting = -1, ready, xy[2];
static int moves, cur;

static void Send(const Peer* p, int type, uint32_t seq, const void* buf, size_t n) {
    if (p->active) SendPacket(listener, &p->addr, type, seq, buf, n);
}

static void Local(const char* text) {
    dprintf(1, "%s", text);
    if (log_fd >= 0) dprintf(log_fd, "%s", text);
}

static void Say(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    Local(buf);
    for (int i = 0; i < MAXOBS; i++) Send(&observers[i], EVENT, 0, buf, strlen(buf));
}

static void PrintBoards(const Peer* p) {
    for (int i = 0; i < 2; i++) {
        const Board* b = &boards[i];
        char buf[1024];
        int n = snprintf(buf, sizeof(buf), "Поле игрока %d (только проверенные клетки):\n   ", i);
        for (int x = 0; x < b->width; x++) n += snprintf(buf + n, sizeof(buf) - n, "%c ", 'A' + x);
        for (int y = 0; y < b->height; y++) {
            n += snprintf(buf + n, sizeof(buf) - n, "\n%2d ", y + 1);
            for (int x = 0; x < b->width; x++)
                n += snprintf(buf + n, sizeof(buf) - n, "%c ", !b->shot[y][x] ? '.' : b->cell[y][x] ? 'X' : 'o');
        }
        snprintf(buf + n, sizeof(buf) - n, "\n");
        if (p) Send(p, EVENT, 0, buf, strlen(buf));
        else Say("%s", buf);
    }
}

static int Same(const Peer* p, const struct sockaddr_in* a) {
    return p->active && p->addr.sin_port == a->sin_port && p->addr.sin_addr.s_addr == a->sin_addr.s_addr;
}

static void Disconnect(int id) {
    if (!players[id].active) return;
    players[id].active = 0;
    Say("Игрок %d отключился\n", id);
}

static void Register(const struct sockaddr_in* a, int id) {
    const char* text = "Клиент отключён управляющей программой\n";
    if (blocked[id]) {
        SendPacket(listener, a, STOP, 0, text, strlen(text)); return;
    }
    Peer* p = NULL;
    if (id < 2) {
        p = &players[id];
        if (p->active && !Same(p, a)) return;
    } else {
        for (int i = 0; i < MAXOBS; i++) if (Same(&observers[i], a)) { p = &observers[i]; break; }
        if (!p) for (int i = 0; i < MAXOBS; i++) if (!observers[i].active) { p = &observers[i]; break; }
        if (!p) return;
    }
    int fresh = !p->active;
    *p = (Peer){1, *a, Now()};
    char buf[128];
    if (id < 2) snprintf(buf, sizeof(buf), "Игрок %d подключён, стратегия %s\n", id, saved[id].strat);
    else snprintf(buf, sizeof(buf), "Наблюдатель подключён\n");
    Send(p, ACK, 0, buf, strlen(buf));
    if (!fresh) return;
    if (id < 2) Say("Игрок %d подключился\n", id);
    else {
        Say("Наблюдатель подключился\n");
        snprintf(buf, sizeof(buf), "Текущее состояние: ходов %d, активный игрок %d\n", moves, cur);
        Send(p, EVENT, 0, buf, strlen(buf));
        PrintBoards(p);
    }
}

static void Control(const struct sockaddr_in* a, int id, int on) {
    const char* text = "Клиент отключён управляющей программой\n";
    if (blocked[id] != !on) {
        blocked[id] = !on;
        if (!on && id < 2) {
            Send(&players[id], STOP, 0, text, strlen(text)); Disconnect(id);
        } else if (!on) {
            for (int i = 0; i < MAXOBS; i++) {
                Send(&observers[i], STOP, 0, text, strlen(text)); observers[i].active = 0;
            }
        }
        Say("Управление: %s, роль %d\n", on ? "подключение разрешено" : "подключение запрещено", id);
    }
    text = on ? "Подключение разрешено\n" : "Клиенты отключены\n";
    SendPacket(listener, a, ACK, 0, text, strlen(text));
}

// Один UDP-сокет обслуживает все роли. Без heartbeat клиент считается отключённым.
static void Service(int timeout) {
    long long now = Now();
    for (int i = 0; i < 2; i++) if (players[i].active && now - players[i].last > TIMEOUT) Disconnect(i);
    for (int i = 0; i < MAXOBS; i++) if (observers[i].active && now - observers[i].last > TIMEOUT)
        observers[i].active = 0;
    struct pollfd pf = {listener, POLLIN, 0};
    if (poll(&pf, 1, timeout) <= 0) return;
    Packet p; struct sockaddr_in a;
    if (ReadPacket(listener, &a, &p)) return;
    if (p.type == HELLO && p.seq <= 2 && !p.len) { Register(&a, p.seq); return; }
    if ((p.type == OFF || p.type == ON) && p.seq <= 2 && !p.len) { Control(&a, p.seq, p.type == ON); return; }
    for (int i = 0; i < 2; i++) if (Same(&players[i], &a)) {
        if (p.type == BYE) Disconnect(i);
        if (p.type != SHOT || p.len != 8) return;
        players[i].last = Now();
        // Повторная датаграмма не должна менять поле второй раз.
        if (p.seq && p.seq == replied[i]) {
            Send(&players[i], REPLY, p.seq, replies[i], strlen(replies[i])); return;
        }
        if (i == waiting && p.seq == turn && players[0].active && players[1].active) {
            uint32_t data[2]; memcpy(data, p.data, sizeof(data));
            xy[0] = ntohl(data[0]); xy[1] = ntohl(data[1]); ready = 1;
        }
        return;
    }
    if (p.type == BYE) for (int i = 0; i < MAXOBS; i++) if (Same(&observers[i], &a)) observers[i].active = 0;
}

static void SendTurn(int id) {
    const Player* p = &saved[id];
    Turn t = {htonl(p->width), htonl(p->height), htonl(p->touch), htonl(p->repeat),
        htonl(p->rng >> 32), htonl(p->rng), {0}, {{0}}};
    memcpy(t.strat, p->strat, 8);
    for (int y = 0; y < MAXN; y++) for (int x = 0; x < MAXN; x++) t.known[y][x] = p->known[y][x];
    Send(&players[id], TURN, turn, &t, sizeof(t));
}

static int WaitShot(int id) {
    waiting = id; ready = 0; turn++;
    long long sent = 0;
    while (!g_stop && !ready) {
        if (players[0].active && players[1].active && Now() - sent >= HEARTBEAT) {
            SendTurn(id); sent = Now();
        }
        Service(30);
    }
    waiting = -1;
    return g_stop ? -1 : 0;
}

static void Finish(const char* text) {
    Local(text);
    // UDP не имеет EOF. Несколько раз отправляем итог и команду завершения.
    for (int k = 0; k < 5; k++) {
        for (int i = 0; i < 2; i++) Send(&players[i], STOP, 0, text, strlen(text));
        for (int i = 0; i < MAXOBS; i++) Send(&observers[i], STOP, 0, text, strlen(text));
        long long end = Now() + 100;
        while (Now() < end) {
            struct pollfd pf = {listener, POLLIN, 0};
            Packet p; struct sockaddr_in a;
            if (poll(&pf, 1, 20) > 0 && !ReadPacket(listener, &a, &p)) {
                if (p.type == HELLO || p.type == SHOT)
                    SendPacket(listener, &a, STOP, 0, text, strlen(text));
            }
        }
    }
}

static int Fight(const Config* c) {
    for (int i = 0; i < 2; i++) {
        uint64_t rng = ((uint64_t)c->seed * 31 + 7 + i * 1000) * 0x9E3779B97F4A7C15ull;
        if (BoardPlace(&boards[i], c, &rng)) { Say("Не удалось расставить флот\n"); return 3; }
        PlayerInit(&saved[i], c, i, c->seed);
    }
    cur = c->first;
    Say("Поля подготовлены: %dx%d, кораблей %d\n", c->width, c->height, c->count);
    Say("Ожидание игроков 0 и 1\n");
    while (!g_stop && (!players[0].active || !players[1].active)) Service(100);
    int code = 0, winner = -1;
    int shots[2] = {0}, hits[2] = {0}, sunk[2] = {0};
    PrintBoards(NULL);
    while (!g_stop && (!c->max_moves || moves < c->max_moves)) {
        Say("Ход игрока %d\n", cur);
        if (WaitShot(cur)) break;
        if (xy[0] < 0 || xy[0] >= c->width || xy[1] < 0 || xy[1] >= c->height) { code = 4; break; }
        Result r = BoardShoot(&boards[1 - cur], xy[0], xy[1]);
        // Генератор и известные клетки сохраняются только после принятого выстрела.
        if (strcmp(saved[cur].strat, "human")) {
            int x, y;
            PlayerChoose(&saved[cur], &x, &y);
        }
        PlayerOnResult(&saved[cur], xy[0], xy[1], &r);
        snprintf(replies[cur], sizeof(replies[cur]), "Выстрел %c%d: %s\n", 'A' + xy[0], xy[1] + 1, ResultName(r.kind));
        replied[cur] = turn;
        Send(&players[cur], REPLY, turn, replies[cur], strlen(replies[cur]));
        if (r.kind == REPEAT && !c->repeat) { Say("Повтор запрещён, выберите другую клетку\n"); continue; }
        moves++; shots[cur]++;
        if (r.kind == HIT || r.kind == SUNK) hits[cur]++;
        if (r.kind == SUNK) sunk[cur]++;
        Say("Ход %3d. Игрок %d -> %c%d: %s\n", moves, cur, 'A' + xy[0], xy[1] + 1,
            r.kind == REPEAT ? "повтор, потеря хода" : ResultName(r.kind));
        const char* error = BoardCheck(&boards[1 - cur]);
        if (error) { Say("Нарушение: %s\n", error); code = 4; break; }
        PrintBoards(NULL);
        if (!boards[1 - cur].alive) { winner = cur; break; }
        if (!c->again || r.kind == MISS || r.kind == REPEAT) {
            cur = 1 - cur; Say("Смена игрока -> %d\n", cur);
        }
        long long end = Now() + c->delay;
        while (!g_stop && Now() < end) Service(10);
        Service(0);
    }
    char text[512];
    if (g_stop) snprintf(text, sizeof(text), "Бой прерван сигналом %d\n", (int)g_stop);
    else if (winner >= 0) snprintf(text, sizeof(text), "Победил игрок %d за %d ходов\n", winner, moves);
    else if (code) snprintf(text, sizeof(text), "Бой завершён с ошибкой\n");
    else snprintf(text, sizeof(text), "Лимит %d ходов: ничья\n", moves);
    for (int i = 0; i < 2; i++) {
        size_t n = strlen(text);
        snprintf(text + n, sizeof(text) - n, "Игрок %d: выстрелов %d, попаданий %d, уничтожено %d\n", i, shots[i], hits[i], sunk[i]);
    }
    Finish(text);
    return g_stop ? 128 + g_stop : code;
}

int Play(const Config* c) {
    if (strcmp(c->log, "none")) {
        log_fd = open(c->log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log_fd < 0) { perror("журнал"); return 2; }
    }
    listener = OpenConnection(1);
    if (listener < 0) { perror("server"); if (log_fd >= 0) close(log_fd); return 2; }
    Say("Бой 1, seed=%u\n", c->seed);
    int code = Fight(c);
    close(listener);
    if (log_fd >= 0) close(log_fd);
    return code;
}

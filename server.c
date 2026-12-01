/* server.c - Hearth & Hand: multi-client TCP shop server
 *
 * Features: inventory reservation (with timeout), checkout, order states.
 * Design:   one thread per client; one global mutex protects all shared data.
 * Protocol: plain text, one command per line (try it with the client or telnet).
 *
 * Build:  gcc -Wall -pthread -o server server.c
 * Run:    ./server            (listens on port 5000)
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define PORT          5000
#define MAX_PRODUCTS  8
#define MAX_RES       100        /* reservations that can exist at once */
#define MAX_ORDERS    100
#define MAX_ITEMS     MAX_PRODUCTS
#define MAX_PER_LINE  10
#define RESERVE_SEC   120        /* a reservation is held for 2 minutes   */
#define PAY_SEC       300        /* an unpaid order is held for 5 minutes */
#define ADMIN_PW      "admin123"

/* ---------------------------------------------------------------- data */

typedef struct {
    int  id;
    char name[32];
    int  price;       /* rupees */
    int  stock;       /* available to reserve */
    int  reserved;    /* held by carts / unpaid orders (not sold yet) */
} Product;

typedef struct {
    int    active;
    int    client;
    int    pid;
    int    qty;
    time_t expires;
} Reservation;

typedef enum { CREATED, PAID, SHIPPED, DELIVERED, CANCELLED } State;
static const char *state_name[] = { "CREATED", "PAID", "SHIPPED", "DELIVERED", "CANCELLED" };

typedef struct {
    int    id, client, n, total;
    char   customer[32];
    int    pid[MAX_ITEMS], qty[MAX_ITEMS];
    State  state;
    time_t created;
} Order;

typedef struct { int fd, id, admin; } Client;

static Product products[MAX_PRODUCTS] = {
    {1, "Cast Iron Skillet",  2499, 5, 0},
    {2, "Teak Spoon Set",      649, 10, 0},
    {3, "Block-Print Bedsheet",2199, 4, 0},
    {4, "Woven Jute Rug",      3299, 2, 0},
    {5, "Soy Candle",           549, 20, 0},
    {6, "Neem Wood Comb",       299, 30, 0},
    {7, "Steel Bottle",        1199, 8, 0},
    {8, "Linen Notebook",       349, 15, 0},
};
static Reservation res[MAX_RES];
static Order       orders[MAX_ORDERS];
static int         n_orders = 0, next_client = 1;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;   /* guards everything above */

/* ---------------------------------------------------------------- helpers */

static void say(int fd, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    send(fd, buf, strlen(buf), MSG_NOSIGNAL);
}

static Product *find_product(int id)
{
    int i;
    for (i = 0; i < MAX_PRODUCTS; i++)
        if (products[i].id == id) return &products[i];
    return NULL;
}

static Order *find_order(int id)
{
    return (id >= 1 && id <= n_orders) ? &orders[id - 1] : NULL;
}

/* Stock bookkeeping. Callers must hold `lock`. */
static void release_reservation(Reservation *r)
{
    Product *p = find_product(r->pid);
    p->reserved -= r->qty;
    p->stock    += r->qty;
    r->active = 0;
}

static void cancel_order(Order *o)
{
    int i;
    for (i = 0; i < o->n; i++) {
        Product *p = find_product(o->pid[i]);
        if (o->state == CREATED) p->reserved -= o->qty[i];   /* was only held */
        p->stock += o->qty[i];                                /* back on the shelf */
    }
    o->state = CANCELLED;
}

/* Gives back stock from timed-out reservations and unpaid orders. */
static void expire_all(void)
{
    time_t now = time(NULL);
    int i;
    for (i = 0; i < MAX_RES; i++)
        if (res[i].active && res[i].expires < now) release_reservation(&res[i]);
    for (i = 0; i < n_orders; i++)
        if (orders[i].state == CREATED && now - orders[i].created > PAY_SEC) cancel_order(&orders[i]);
}

/* ---------------------------------------------------------------- commands (lock is held) */

static void cmd_help(int fd)
{
    say(fd,
        "Commands:\n"
        "  LIST                      show products\n"
        "  RESERVE <id> <qty>        hold items for %d seconds\n"
        "  CART                      show your reservations\n"
        "  RELEASE <id>              give a reservation back\n"
        "  CHECKOUT <your name>      turn reservations into an order (state CREATED)\n"
        "  PAY <order>               pay for it (state PAID)\n"
        "  CANCEL <order>            cancel (only before SHIPPED)\n"
        "  STATUS <order>            show an order and its state\n"
        "  ORDERS                    your orders\n"
        "  ADMIN <password>          become admin, then: SHIP <order>, DELIVER <order>\n"
        "  QUIT\n", RESERVE_SEC);
}

static void cmd_list(int fd)
{
    int i;
    say(fd, "ID  %-22s %8s %9s %6s\n", "Product", "Price", "Available", "Held");
    for (i = 0; i < MAX_PRODUCTS; i++)
        say(fd, "%-3d %-22s %8d %9d %6d\n", products[i].id, products[i].name,
            products[i].price, products[i].stock, products[i].reserved);
}

static void cmd_reserve(Client *c, int pid, int qty)
{
    Product *p = find_product(pid);
    Reservation *mine = NULL, *spare = NULL;
    int i;

    if (!p)                                { say(c->fd, "ERR no such product\n"); return; }
    if (qty < 1 || qty > MAX_PER_LINE)     { say(c->fd, "ERR quantity must be 1-%d\n", MAX_PER_LINE); return; }

    for (i = 0; i < MAX_RES; i++) {
        if (res[i].active && res[i].client == c->id && res[i].pid == pid) mine = &res[i];
        if (!res[i].active && !spare) spare = &res[i];
    }
    if (mine && mine->qty + qty > MAX_PER_LINE) { say(c->fd, "ERR max %d per item\n", MAX_PER_LINE); return; }
    if (p->stock < qty)                    { say(c->fd, "ERR only %d available\n", p->stock); return; }
    if (!mine) {
        if (!spare) { say(c->fd, "ERR server busy, try later\n"); return; }
        mine = spare;
        mine->active = 1; mine->client = c->id; mine->pid = pid; mine->qty = 0;
    }
    mine->qty    += qty;
    mine->expires = time(NULL) + RESERVE_SEC;
    p->stock     -= qty;
    p->reserved  += qty;
    say(c->fd, "OK reserved %d x %s (you hold %d, expires in %d s)\n", qty, p->name, mine->qty, RESERVE_SEC);
}

static void cmd_cart(Client *c)
{
    int i, any = 0, total = 0;
    time_t now = time(NULL);
    for (i = 0; i < MAX_RES; i++) {
        Product *p;
        if (!res[i].active || res[i].client != c->id) continue;
        p = find_product(res[i].pid);
        say(c->fd, "  %d x %-22s = %6d   (%ld s left)\n", res[i].qty, p->name,
            res[i].qty * p->price, (long)(res[i].expires - now));
        total += res[i].qty * p->price;
        any = 1;
    }
    if (any) say(c->fd, "  Total: Rs %d\n", total);
    else     say(c->fd, "  Your cart is empty.\n");
}

static void cmd_release(Client *c, int pid)
{
    int i;
    for (i = 0; i < MAX_RES; i++)
        if (res[i].active && res[i].client == c->id && res[i].pid == pid) {
            release_reservation(&res[i]);
            say(c->fd, "OK released\n");
            return;
        }
    say(c->fd, "ERR you have no reservation for that product\n");
}

static void cmd_checkout(Client *c, const char *customer)
{
    Order *o;
    int i;

    if (!customer[0])             { say(c->fd, "ERR usage: CHECKOUT <your name>\n"); return; }
    if (n_orders >= MAX_ORDERS)   { say(c->fd, "ERR order book full\n"); return; }

    o = &orders[n_orders];
    memset(o, 0, sizeof *o);
    for (i = 0; i < MAX_RES; i++) {
        Product *p;
        if (!res[i].active || res[i].client != c->id) continue;
        p = find_product(res[i].pid);
        o->pid[o->n] = res[i].pid;
        o->qty[o->n] = res[i].qty;
        o->total    += res[i].qty * p->price;
        o->n++;
        res[i].active = 0;        /* stock stays in p->reserved: now owned by the order */
    }
    if (o->n == 0) { say(c->fd, "ERR your cart is empty (reservations may have expired)\n"); return; }

    o->id = ++n_orders;
    o->client = c->id;
    o->state = CREATED;
    o->created = time(NULL);
    snprintf(o->customer, sizeof o->customer, "%s", customer);
    say(c->fd, "OK order #%d CREATED, total Rs %d. PAY within %d s or it is cancelled.\n", o->id, o->total, PAY_SEC);
}

static void cmd_pay(Client *c, int id)
{
    Order *o = find_order(id);
    int i;
    if (!o || o->client != c->id)  { say(c->fd, "ERR no such order of yours\n"); return; }
    if (o->state != CREATED)       { say(c->fd, "ERR cannot pay: order is %s\n", state_name[o->state]); return; }
    for (i = 0; i < o->n; i++) find_product(o->pid[i])->reserved -= o->qty[i];   /* held -> sold */
    o->state = PAID;
    say(c->fd, "OK payment of Rs %d received. Order #%d is PAID.\n", o->total, o->id);
}

static void cmd_cancel(Client *c, int id)
{
    Order *o = find_order(id);
    if (!o || (o->client != c->id && !c->admin)) { say(c->fd, "ERR no such order of yours\n"); return; }
    if (o->state != CREATED && o->state != PAID) { say(c->fd, "ERR cannot cancel: order is %s\n", state_name[o->state]); return; }
    cancel_order(o);
    say(c->fd, "OK order #%d CANCELLED, stock returned%s.\n", o->id, "");
}

static void show_order(int fd, const Order *o)
{
    int i;
    say(fd, "  Order #%d  customer=%s  state=%s  total=Rs %d\n", o->id, o->customer, state_name[o->state], o->total);
    for (i = 0; i < o->n; i++)
        say(fd, "    %d x %s\n", o->qty[i], find_product(o->pid[i])->name);
}

static void cmd_status(Client *c, int id)
{
    Order *o = find_order(id);
    if (!o) say(c->fd, "ERR no such order\n"); else show_order(c->fd, o);
}

static void cmd_orders(Client *c)
{
    int i, any = 0;
    for (i = 0; i < n_orders; i++)
        if (orders[i].client == c->id) { show_order(c->fd, &orders[i]); any = 1; }
    if (!any) say(c->fd, "  You have no orders.\n");
}

/* admin moves an order forward: PAID -> SHIPPED -> DELIVERED */
static void cmd_advance(Client *c, int id, State from, State to)
{
    Order *o = find_order(id);
    if (!c->admin)                 { say(c->fd, "ERR admin only\n"); return; }
    if (!o)                        { say(c->fd, "ERR no such order\n"); return; }
    if (o->state != from)          { say(c->fd, "ERR order is %s, expected %s\n", state_name[o->state], state_name[from]); return; }
    o->state = to;
    say(c->fd, "OK order #%d is now %s\n", o->id, state_name[to]);
}

/* Runs one command line. Returns 1 when the client wants to quit. */
static int handle(Client *c, const char *line)
{
    char cmd[16] = "", text[64] = "";
    int x = 0, y = 0, i, quit = 0;

    sscanf(line, "%15s", cmd);
    for (i = 0; cmd[i]; i++) cmd[i] = (char)toupper((unsigned char)cmd[i]);

    pthread_mutex_lock(&lock);
    expire_all();

    if      (!cmd[0])                   { /* empty line: ignore */ }
    else if (!strcmp(cmd, "HELP"))      cmd_help(c->fd);
    else if (!strcmp(cmd, "LIST"))      cmd_list(c->fd);
    else if (!strcmp(cmd, "RESERVE"))   { if (sscanf(line, "%*s %d %d", &x, &y) == 2) cmd_reserve(c, x, y);
                                          else say(c->fd, "ERR usage: RESERVE <id> <qty>\n"); }
    else if (!strcmp(cmd, "CART"))      cmd_cart(c);
    else if (!strcmp(cmd, "RELEASE"))   { if (sscanf(line, "%*s %d", &x) == 1) cmd_release(c, x);
                                          else say(c->fd, "ERR usage: RELEASE <id>\n"); }
    else if (!strcmp(cmd, "CHECKOUT"))  { sscanf(line, "%*s %31[^\r\n]", text); cmd_checkout(c, text); }
    else if (!strcmp(cmd, "PAY"))       { if (sscanf(line, "%*s %d", &x) == 1) cmd_pay(c, x);
                                          else say(c->fd, "ERR usage: PAY <order>\n"); }
    else if (!strcmp(cmd, "CANCEL"))    { if (sscanf(line, "%*s %d", &x) == 1) cmd_cancel(c, x);
                                          else say(c->fd, "ERR usage: CANCEL <order>\n"); }
    else if (!strcmp(cmd, "STATUS"))    { if (sscanf(line, "%*s %d", &x) == 1) cmd_status(c, x);
                                          else say(c->fd, "ERR usage: STATUS <order>\n"); }
    else if (!strcmp(cmd, "ORDERS"))    cmd_orders(c);
    else if (!strcmp(cmd, "ADMIN"))     { sscanf(line, "%*s %63s", text);
                                          c->admin = (strcmp(text, ADMIN_PW) == 0);
                                          say(c->fd, c->admin ? "OK admin mode\n" : "ERR wrong password\n"); }
    else if (!strcmp(cmd, "SHIP"))      { if (sscanf(line, "%*s %d", &x) == 1) cmd_advance(c, x, PAID, SHIPPED);
                                          else say(c->fd, "ERR usage: SHIP <order>\n"); }
    else if (!strcmp(cmd, "DELIVER"))   { if (sscanf(line, "%*s %d", &x) == 1) cmd_advance(c, x, SHIPPED, DELIVERED);
                                          else say(c->fd, "ERR usage: DELIVER <order>\n"); }
    else if (!strcmp(cmd, "QUIT"))      { say(c->fd, "Bye!\n"); quit = 1; }
    else                                say(c->fd, "ERR unknown command (type HELP)\n");

    pthread_mutex_unlock(&lock);
    return quit;
}

/* ---------------------------------------------------------------- one thread per client */

static void *client_thread(void *arg)
{
    Client *c = arg;
    FILE *in = fdopen(c->fd, "r");
    char line[256];
    int i;

    say(c->fd, "Welcome to Hearth & Hand (you are client %d). Type HELP.\n", c->id);
    while (in && fgets(line, sizeof line, in))
        if (handle(c, line)) break;

    /* disconnected: give back anything still only reserved (orders are kept) */
    pthread_mutex_lock(&lock);
    for (i = 0; i < MAX_RES; i++)
        if (res[i].active && res[i].client == c->id) release_reservation(&res[i]);
    pthread_mutex_unlock(&lock);

    printf("client %d disconnected\n", c->id);
    if (in) fclose(in); else close(c->fd);   /* fclose also closes the socket */
    free(c);
    return NULL;
}

int main(void)
{
    int srv, yes = 1;
    struct sockaddr_in addr;

    signal(SIGPIPE, SIG_IGN);
    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    memset(&addr, 0, sizeof addr);
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(PORT);
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(srv, 16) < 0)                                  { perror("listen"); return 1; }
    printf("Hearth & Hand server listening on port %d\n", PORT);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t len = sizeof peer;
        int fd = accept(srv, (struct sockaddr *)&peer, &len);
        Client *c;
        pthread_t t;
        if (fd < 0) continue;

        c = malloc(sizeof *c);
        c->fd = fd; c->admin = 0;
        pthread_mutex_lock(&lock);
        c->id = next_client++;
        pthread_mutex_unlock(&lock);

        printf("client %d connected from %s\n", c->id, inet_ntoa(peer.sin_addr));
        if (pthread_create(&t, NULL, client_thread, c) != 0) { close(fd); free(c); continue; }
        pthread_detach(t);
    }
}

/* tls_cli.c - MyOS's TLS client on a PC, for tests/tls_test.py:
 *   tls_cli <roots.pem> <host> <port> <YYYYMMDD> [path] [HHMMSS]
 * Connects to 127.0.0.1:port as <host>, prints "OK <info> | <issued to> | <issued by>" and the reply,
 * or "ERR <reason>". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include "../apps/tls.h"
static int sock_send(void *c, const void *d, int n) { int k = send(*(int *)c, d, n, 0); return k < 0 ? (errno == EAGAIN ? 0 : -1) : k; }
static int sock_recv(void *c, void *b, int n) { int k = recv(*(int *)c, b, n, MSG_DONTWAIT); if (k == 0) return -1; if (k < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1; return k; }
static int waits;
static int sock_wait(void *c) { (void)c; usleep(2000); return ++waits > 5000 ? -1 : 0; }
static void rnd(void *c, uint8_t *o, int n) { (void)c; FILE *f = fopen("/dev/urandom", "rb"); if (fread(o, 1, n, f) != (size_t)n) exit(3); fclose(f); }
static struct x509_store roots; static struct tls t;
int main(int argc, char **argv) {
    if (argc < 5) return 2;
    FILE *f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *pem = malloc(n + 1); n = (long)fread(pem, 1, n, f); fclose(f);
    int nr = x509_load_pem(&roots, pem, n);
    static struct x509_revoked_list rl;                    /* MYOS_REVOKED=<file>: a revoked-fingerprints list */
    if (getenv("MYOS_REVOKED")) {
        FILE *g = fopen(getenv("MYOS_REVOKED"), "rb"); static char tx[65536]; int m = (int)fread(tx, 1, sizeof tx, g); fclose(g);
        x509_load_revoked(&rl, tx, m); x509_revoked = &rl;
    }
    fprintf(stderr, "roots: %d\n", nr);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(atoi(argv[3])) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, (void *)&a, sizeof a) < 0) { printf("ERR connect\n"); return 1; }
    struct tls_io io = { &s, sock_send, sock_recv, sock_wait, rnd };
    if (tls_connect(&t, &io, argv[2], &roots, atoi(argv[4]), argc > 6 ? atoi(argv[6]) : 120000) != 0) { printf("ERR %s\n", t.err); return 1; }
    printf("OK %s | %s | %s\n", t.info, t.issued_to, t.issued_by);
    char req[512]; snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", argc > 5 ? argv[5] : "/", argv[2]);
    tls_send(&t, req, strlen(req));
    static char buf[1 << 20]; int got = 0; waits = 0;
    for (;;) { int k = tls_recv(&t, buf + got, sizeof buf - got - 1); if (k < 0) break; if (k == 0) { if (sock_wait(0) < 0) break; continue; } got += k; }
    buf[got] = 0;
    printf("BYTES %d\n%s\n", got, buf);
    tls_close(&t);
    return 0;
}

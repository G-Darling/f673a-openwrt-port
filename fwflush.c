/*
 * fwflush - flush all iptables tables/chains via libip4tc (no iptables binary needed).
 * Cross-compile: arm-linux-gnueabi-gcc -Os -shared -fPIC fwflush.c -ldl -o fwflush.so
 *   or link directly: arm-linux-gnueabi-gcc -Os fwflush.c -L. -lip4tc -o fwflush
 *
 * We use dlopen() so the binary has no hard DT_NEEDED on libip4tc and works
 * even when the loader path differs. Run as root (CAP_NET_ADMIN).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>

typedef void *iptc_handle_t;

/* libip4tc API (iptables 1.8.x / libxtables.so.12) */
static iptc_handle_t (*p_init)(const char *);
static const char *(*p_first_chain)(iptc_handle_t *);
static const char *(*p_next_chain)(iptc_handle_t *);
static int (*p_flush_entries)(const char *, iptc_handle_t *);
static int (*p_set_policy)(const char *, const char *, iptc_handle_t *);
static int (*p_builtin)(const char *, iptc_handle_t *);
static int (*p_commit)(iptc_handle_t *);
static void (*p_free)(iptc_handle_t *);
static const char *(*p_strerror)(int);

static void *load_lib(void) {
    const char *paths[] = {
        "libip4tc.so.2",
        "/usr/lib/libip4tc.so.2",
        "/lib/libip4tc.so.2",
        "libip4tc.so.0",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        void *h = dlopen(paths[i], RTLD_NOW);
        if (h) return h;
    }
    return NULL;
}

static int load_syms(void *h) {
#define SYM(dst, name) do { \
    dst = dlsym(h, name); \
    if (!dst) { fprintf(stderr, "fwflush: missing %s: %s\n", name, dlerror()); return -1; } \
} while (0)
    SYM(p_init, "iptc_init");
    SYM(p_first_chain, "iptc_first_chain");
    SYM(p_next_chain, "iptc_next_chain");
    SYM(p_flush_entries, "iptc_flush_entries");
    SYM(p_set_policy, "iptc_set_policy");
    SYM(p_builtin, "iptc_builtin");
    SYM(p_commit, "iptc_commit");
    SYM(p_free, "iptc_free");
    SYM(p_strerror, "iptc_strerror");
#undef SYM
    return 0;
}

static void flush_table(const char *table) {
    iptc_handle_t h = p_init(table);
    if (!h) {
        /* table absent (e.g. no nat module) - not fatal */
        fprintf(stderr, "fwflush: iptc_init(%s) failed (table may be absent)\n", table);
        return;
    }
    const char *chain;
    int nflush = 0, npol = 0;
    for (chain = p_first_chain(&h); chain; chain = p_next_chain(&h)) {
        if (p_flush_entries(chain, &h) == 0) nflush++;
        if (p_builtin(chain, &h)) {
            if (p_set_policy(chain, "ACCEPT", &h) == 0) npol++;
        }
    }
    int rc = p_commit(&h);
    if (rc == 0)
        printf("fwflush: %s: flushed %d chains, set %d policies ACCEPT, commit OK\n",
               table, nflush, npol);
    else
        fprintf(stderr, "fwflush: %s commit FAILED: %s\n", table,
                p_strerror ? p_strerror(rc) : "?");
    p_free(&h);
}

int main(int argc, char **argv) {
    void *h = load_lib();
    if (!h) {
        fprintf(stderr, "fwflush: cannot load libip4tc.so.2\n");
        return 2;
    }
    if (load_syms(h) != 0) return 3;

    const char *tables[] = {"filter", "nat", "mangle", "raw", "security", NULL};
    if (argc > 1) {
        /* allow explicit table list */
        for (int i = 1; i < argc; i++) flush_table(argv[i]);
    } else {
        for (int i = 0; tables[i]; i++) flush_table(tables[i]);
    }
    dlclose(h);
    printf("fwflush: done\n");
    return 0;
}

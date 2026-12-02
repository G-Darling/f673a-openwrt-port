/*
 * fwflush v76 - flush all iptables tables/chains WITHOUT libip4tc.
 *
 * v74 root cause: OpenWrt 25.12.6 ships firewall4/nftables - there is NO
 * libip4tc.so.2 in the rootfs, so v74's dlopen() silently failed and the
 * cspd INPUT DROP rules survived.
 *
 * v75 talks to the in-kernel legacy iptables API directly with setsockopt:
 *   IPT_SO_GET_INFO  -> per-table hooks/counts
 *   IPT_SO_SET_REPLACE -> whole table replaced by an all-ACCEPT empty table
 * (exactly what "iptables -F; iptables -P ACCEPT" produces via libiptc).
 * cspd can push rules into the kernel through this same API, so it works.
 * No userspace library needed; pure musl, soft-float safe (no FP at all).
 *
 * Build (OpenWrt SDK musl arm):
 *   *-linux-muslgnueabi-gcc -Os fwflush75.c -o sbin/fwflush -static? no: dynamic musl
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>

#define IFNAMSIZ 16
#define NF_INET_NUMHOOKS 5
#define NF_DROP 0
#define NF_ACCEPT 1
#define IPT_POLICY_ACCEPT (-NF_ACCEPT - 1) /* -2: libiptc "policy ACCEPT" verdict */

/* setsockopt/getsockopt requests (linux/netfilter_ipv4/ip_tables.h, stable ABI) */
#define IPT_BASE_CTL 64
#define IPT_SO_SET_REPLACE IPT_BASE_CTL         /* 64 */
#define IPT_SO_GET_INFO IPT_BASE_CTL            /* 64 */
#define IPT_SO_GET_ENTRIES (IPT_BASE_CTL + 1)   /* 65 */

struct xt_counters {
	unsigned long long pcnt, bcnt;
};

struct ipt_ip {
	struct in_addr src, dst, smsk, dmsk;
	char iniface[IFNAMSIZ], outiface[IFNAMSIZ];
	unsigned char iniface_mask[IFNAMSIZ], outiface_mask[IFNAMSIZ];
	unsigned short proto;
	unsigned char flags, invflags;
};

struct xt_entry_target {
	unsigned short target_size;
	char name[29]; /* XT_EXTENSION_MAXNAMELEN */
	unsigned char revision;
	/* target data follows */
};

struct ipt_entry {
	struct ipt_ip ip;
	unsigned int nfcache;
	unsigned short target_offset;
	unsigned short next_offset;
	unsigned int comefrom;
	struct xt_counters counters;
	/* target follows */
};

struct ipt_getinfo {
	char name[32];
	unsigned int valid_hooks;
	unsigned int hook_entry[NF_INET_NUMHOOKS];
	unsigned int underflow[NF_INET_NUMHOOKS];
	unsigned int num_entries;
	unsigned int size;
};

struct ipt_replace {
	char name[32];
	unsigned int valid_hooks;
	unsigned int num_entries;
	unsigned int size;
	unsigned int hook_entry[NF_INET_NUMHOOKS];
	unsigned int underflow[NF_INET_NUMHOOKS];
	unsigned int num_counters;
	struct xt_counters *counters;
	/* entries[] follows */
};

/* one "policy ACCEPT" entry: standard target, verdict = IPT_POLICY_ACCEPT */
#define T_SIZE (sizeof(struct xt_entry_target))              /* 32 */
#define ENTRY_SIZE (sizeof(struct ipt_entry) + T_SIZE + 4)   /* 112+32+4=148 */

static int build_entry(unsigned char *p, unsigned int verdict)
{
	struct ipt_entry *e = (struct ipt_entry *)p;
	struct xt_entry_target *t = (struct xt_entry_target *)(p + sizeof(struct ipt_entry));
	int *v = (int *)(p + sizeof(struct ipt_entry) + T_SIZE);

	memset(p, 0, ENTRY_SIZE);
	/* ip: all-zero matches everything */
	e->nfcache = 0;
	e->target_offset = sizeof(struct ipt_entry);
	e->next_offset = (unsigned short)ENTRY_SIZE;
	e->comefrom = 0;
	/* counters zeroed */
	/* xt_check_entry_offsets requires u.target_size == next_offset - target_offset */
	t->target_size = (unsigned short)(ENTRY_SIZE - sizeof(struct ipt_entry)); /* 36 */
	/* XT_STANDARD_TARGET is the EMPTY STRING "" in the kernel UAPI, NOT
	 * "standard"! check_underflow() does strcmp(name, XT_STANDARD_TARGET)
	 * and rejects anything else with -EINVAL. v75 filled "standard" (bug),
	 * so every SET_REPLACE failed and the flush silently did nothing. */
	memset(t->name, 0, sizeof(t->name));
	t->revision = 0;
	/* verdict stored as -NF_ACCEPT-1 == -2; kernel check_underflow computes
	 * -verdict-1 == NF_ACCEPT(1) -> accepted. */
	*v = verdict;
	return 0;
}

static int flush_table(int fd, const char *table)
{
	struct ipt_getinfo info;
	struct xt_counters *cnt;
	struct ipt_replace *repl;
	unsigned char *ent;
	socklen_t sz = sizeof(info);
	unsigned int hooks[NF_INET_NUMHOOKS];
	int nhooks = 0, i, idx, rc;

	memset(&info, 0, sizeof(info));
	strncpy(info.name, table, sizeof(info.name) - 1);
	if (getsockopt(fd, IPPROTO_IP, IPT_SO_GET_INFO, &info, &sz) != 0) {
		printf("fwflush76: %s: no table (errno=%d) - skip\n", table, errno);
		return -1;
	}

	for (i = 0; i < NF_INET_NUMHOOKS; i++)
		if (info.valid_hooks & (1u << i))
			hooks[nhooks++] = i;

	/* build replace: one ACCEPT-policy entry per valid hook */
	size_t size = (size_t)nhooks * ENTRY_SIZE;
	repl = calloc(1, sizeof(*repl) + size);
	if (!repl) return -1;
	cnt = calloc(nhooks, sizeof(*cnt));
	if (!cnt) { free(repl); return -1; }
	ent = (unsigned char *)(repl + 1);

	strncpy(repl->name, table, sizeof(repl->name) - 1);
	repl->valid_hooks = info.valid_hooks;
	repl->num_entries = nhooks;
	repl->size = (unsigned int)size;
	repl->num_counters = nhooks;
	repl->counters = cnt;

	for (idx = 0; idx < nhooks; idx++) {
		i = (int)hooks[idx];
		repl->hook_entry[i] = (unsigned int)(idx * ENTRY_SIZE);
		repl->underflow[i] = (unsigned int)(idx * ENTRY_SIZE);
		build_entry(ent + idx * ENTRY_SIZE, IPT_POLICY_ACCEPT);
	}

	rc = setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, repl,
			(socklen_t)(sizeof(*repl) + size));
	if (rc == 0) {
		printf("fwflush76: %s: flushed %d rules -> policy ACCEPT (%u bytes) OK\n",
		       table, info.num_entries, (unsigned int)size);
	} else {
		printf("fwflush76: %s: SET_REPLACE errno=%d (num_entries=%u size=%u valid_hooks=%#x)\n",
		       table, errno, info.num_entries, info.size, info.valid_hooks);
	}
	free(repl);
	free(cnt);
	return rc;
}

int main(int argc, char **argv)
{
	static const char *tables[] = { "filter", "nat", "mangle", "raw", "security", NULL };
	int fd = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
	int i, rc = 0;

	if (fd < 0) {
		printf("fwflush76: socket failed errno=%d\n", errno);
		return 2;
	}
	if (argc > 1) {
		for (i = 1; i < argc; i++)
			if (flush_table(fd, argv[i]) < 0) rc = 1;
	} else {
		for (i = 0; tables[i]; i++)
			if (flush_table(fd, tables[i]) < 0) rc = 1;
	}
	close(fd);
	printf("fwflush76: done rc=%d\n", rc);
	return rc;
}

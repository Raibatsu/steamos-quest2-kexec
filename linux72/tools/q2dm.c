// q2dm.c - Stage 1: make one disk out of the pieces of the SteamOS image on internal storage. Only the blocks of that file become reachable.
//   q2dm test MAP DEV         check the map against DEV (the raw userdata partition); changes nothing
//   q2dm open MAP DEV NAME    check, then create /dev/mapper/NAME
//   q2dm seal MAP DISK        write the seal into the last MiB of the opened disk (once, when SteamOS is installed)
//   q2dm sealed MAP DISK      succeed only if the seal matches this map: the image is ours and Quest OS has not moved it since
//   q2dm grown MAP DISK       after "q2pin grow": if the seal of the smaller image is there and its part has not moved, write a new seal for this map
//   q2dm close NAME
// The file system on the disk must leave the last MiB free. Build: aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "q2map.h"
#define MB (1ULL << 20)
#define MAXP 4096
static struct { uint64_t phys, len; } p[MAXP];
static unsigned np; static uint64_t size, hash;
static void die(const char *w) { fprintf(stderr, "q2dm: %s%s%s\n", w, errno ? ": " : "", errno ? strerror(errno) : ""); exit(1); }

static int cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }

static void load(const char *f)
{
	static char t[Q2MAP_SIZE + 1]; int fd = open(f, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || read(fd, t, Q2MAP_SIZE) != Q2MAP_SIZE) die("cannot read the map");
	errno = 0;
	unsigned long long a, b, h; int n = 0; char *c = t, *end = strstr(t, "END ");
	if (!end || sscanf(end, "END %16llx", &h) != 1 || h != q2map_hash(t, end - t)) die("the map is empty or damaged");
	if (sscanf(c, "Q2MAP1 %llu %u\n%n", &a, &np, &n) != 2 || !n || !np || np > MAXP) die("bad map header");
	size = a; hash = h; c += n;
	uint64_t sum = 0;
	for (unsigned i = 0; i < np; i++, c += n) {
		n = 0;
		if (sscanf(c, "%llu %llu\n%n", &a, &b, &n) != 2 || !n || c + n > end) die("bad map line");
		if (!b || a % 4096 || b % 4096 || a + b < a) die("bad piece in the map");
		p[i].phys = a; p[i].len = b; sum += b;
	}
	if (c != end || sum != size || size < 64 * MB) die("the map does not add up");
}

static uint64_t devsize(int fd) { uint64_t s = 0; if (ioctl(fd, BLKGETSIZE64, &s)) die("device size"); return s; }

static struct stat check(const char *dev)
{
	static struct { uint64_t phys, len; } s[MAXP]; struct stat st; int fd = open(dev, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st)) die(dev);
	errno = 0;
	if (!S_ISBLK(st.st_mode)) die("not a block device");
	uint64_t total = devsize(fd); close(fd);
	memcpy(s, p, sizeof(p)); qsort(s, np, sizeof(s[0]), cmp);
	for (unsigned i = 0; i < np; i++)
		if (s[i].phys < 16 * MB || s[i].phys + s[i].len > total || (i && s[i - 1].phys + s[i - 1].len > s[i].phys)) die("the map does not fit this device");
	return st;
}

static int ctl; static union { struct dm_ioctl h; char b[1 << 19]; } d;
static void dm(unsigned long cmd, const char *what, const char *name)
{
	d.h.version[0] = 4; d.h.version[1] = 0; d.h.version[2] = 0; d.h.data_size = sizeof(d); d.h.data_start = sizeof(d.h);
	snprintf(d.h.name, sizeof(d.h.name), "%s", name);
	if (ioctl(ctl, cmd, &d)) die(what);
}
static void opendm(void)
{
	mkdir("/dev/mapper", 0755); ctl = open("/dev/mapper/control", O_RDWR | O_CLOEXEC);
	if (ctl < 0) die("/dev/mapper/control");
}
static void closedm(const char *name) { memset(&d, 0, sizeof(d)); dm(DM_DEV_REMOVE, "remove", name); char n[80]; snprintf(n, sizeof(n), "/dev/mapper/%s", name); unlink(n); }

static void create(struct stat st, const char *name)
{
	char node[80]; snprintf(node, sizeof(node), "/dev/mapper/%s", name);
	opendm(); memset(&d, 0, sizeof(d)); dm(DM_DEV_CREATE, "create", name);
	memset(&d, 0, sizeof(d)); d.h.target_count = np;
	char *q = d.b + sizeof(d.h); uint64_t at = 0;
	for (unsigned i = 0; i < np; i++) {
		struct dm_target_spec *t = (void *)q; char *arg = q + sizeof(*t);
		t->sector_start = at; t->length = p[i].len / 512; strcpy(t->target_type, "linear"); at += t->length;
		int n = sprintf(arg, "%u:%u %llu", major(st.st_rdev), minor(st.st_rdev), (unsigned long long)(p[i].phys / 512));
		t->next = (sizeof(*t) + n + 1 + 7) & ~7; q += t->next;
	}
	char nm[64]; snprintf(nm, sizeof(nm), "%s", name);
	d.h.version[0] = 4; d.h.data_size = sizeof(d); d.h.data_start = sizeof(d.h); strcpy(d.h.name, nm);
	if (ioctl(ctl, DM_TABLE_LOAD, &d)) { int e = errno; closedm(name); errno = e; die("load table"); }
	memset(&d, 0, sizeof(d)); dm(DM_DEV_SUSPEND, "activate", name);	// without the suspend flag this means resume
	unlink(node);
	if (mknod(node, S_IFBLK | 0600, d.h.dev)) die(node);
	printf("%s: %u pieces, %llu MiB\n", node, np, (unsigned long long)(size / MB));
}

static void seal(const char *disk, int write_it)
{
	static char want[4096] __attribute__((aligned(4096))), got[4096] __attribute__((aligned(4096)));
	int fd = open(disk, (write_it ? O_RDWR : O_RDONLY) | O_DIRECT | O_CLOEXEC);
	if (fd < 0) die(disk);
	errno = 0;
	if (devsize(fd) != size) die("the disk size does not match the map");
	snprintf(want, sizeof(want), "Quest2 SteamOS image v1 map %016llx\n", (unsigned long long)hash);
	if (write_it && (pwrite(fd, want, 4096, size - MB) != 4096 || fsync(fd))) die("write seal");
	if (pread(fd, got, 4096, size - MB) != 4096) die("read seal");
	errno = 0;
	if (memcmp(want, got, 4096)) die("the image is not sealed for this map: not installed yet, or Quest OS moved it");
	printf("seal ok\n");
}

// Hash of the map this file had when it was only OLD bytes large (the same text as q2pin export writes). Growing only adds to the end.
static uint64_t oldhash(uint64_t old)
{
	static char t[Q2MAP_SIZE]; unsigned k = 0; uint64_t at = 0;
	while (k < np && at < old) at += p[k++].len;
	if (at < old) return 0;
	size_t n = snprintf(t, sizeof(t), "Q2MAP1 %llu %u\n", (unsigned long long)old, k); at = 0;
	for (unsigned i = 0; i < k; i++) {
		uint64_t l = p[i].len < old - at ? p[i].len : old - at; at += l;
		n += snprintf(t + n, sizeof(t) - n, "%llu %llu\n", (unsigned long long)p[i].phys, (unsigned long long)l);
		if (n > sizeof(t) - 64) return 0;
	}
	return q2map_hash(t, n);
}

static void grown(const char *disk)
{
	static char want[4096] __attribute__((aligned(4096))), got[4096] __attribute__((aligned(4096)));
	int fd = open(disk, O_RDONLY | O_DIRECT | O_CLOEXEC);
	if (fd < 0) die(disk);
	errno = 0;
	if (devsize(fd) != size) die("the disk size does not match the map");
	for (uint64_t old = 1024 * MB; old < size; old += 1024 * MB) {	// images are whole GiB (quest2.sh)
		if (pread(fd, got, 4096, old - MB) != 4096) die("read old seal");
		if (memcmp(got, "Quest2 SteamOS image v1 map ", 28)) continue;
		memset(want, 0, sizeof(want)); snprintf(want, sizeof(want), "Quest2 SteamOS image v1 map %016llx\n", (unsigned long long)oldhash(old));
		if (memcmp(want, got, 4096)) continue;
		close(fd); printf("made larger: %llu -> %llu MiB, the old part is unchanged\n", (unsigned long long)(old / MB), (unsigned long long)(size / MB));
		seal(disk, 1); return;
	}
	errno = 0; die("the image is not sealed for this map: not installed yet, or Quest OS moved it");
}

int main(int c, char **v)
{
	if (c == 3 && !strcmp(v[1], "close")) { opendm(); closedm(v[2]); return 0; }
	if (c < 4) { fprintf(stderr, "usage: q2dm test MAP DEV | open MAP DEV NAME | seal MAP DISK | sealed MAP DISK | grown MAP DISK | close NAME\n"); return 2; }
	load(v[2]);
	if (!strcmp(v[1], "test")) { check(v[3]); printf("map ok: %u pieces, %llu MiB\n", np, (unsigned long long)(size / MB)); }
	else if (!strcmp(v[1], "open") && c == 5) create(check(v[3]), v[4]);
	else if (!strcmp(v[1], "seal")) seal(v[3], 1);
	else if (!strcmp(v[1], "sealed")) seal(v[3], 0);
	else if (!strcmp(v[1], "grown")) grown(v[3]);
	else return 2;
	return 0;
}

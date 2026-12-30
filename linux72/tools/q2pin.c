// q2pin.c - create a pinned file on Quest OS's /data (f2fs) and print where its blocks are. Run as root on Quest OS.
//   q2pin create FILE MIB   new file only (never touches an existing one): pin, allocate, fill with a known pattern, print the map
//   q2pin grow FILE MIB     make a pinned file larger; what is in it stays. On any error it goes back to its old size
//   q2pin map FILE          read-only: print pin state and block map
//   q2pin export FILE OUT   read-only on FILE: write its block map as the fixed-size file Stage 1 reads (see q2dm.c); refuses if FILE is not pinned
//   q2pin check FILE DEV    read-only: compare the pattern in FILE's blocks as seen on block device DEV (f2fs's own device)
// Block numbers are byte offsets on the device f2fs is mounted from. Build: aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>
#include "q2map.h"
#define SET_PIN _IOW(0xf5, 13, uint32_t)
#define GET_PIN _IOR(0xf5, 14, uint32_t)
#define F2FS_MAGIC 0xF2F52010
#define MAXEXT 4096
#define MB (1ULL << 20)
#define RESERVE (4096 * MB)	// always leave this much free for Quest OS

static uint64_t buf[MB / 8];
static void die(const char *w) { fprintf(stderr, "q2pin: %s: %s\n", w, errno ? strerror(errno) : "refused"); exit(1); }
static void pattern(uint64_t mib) { static uint64_t have = -1; if (have == mib) return; have = mib; for (unsigned i = 0; i < MB / 8; i++) buf[i] = (mib * MB + i * 8) * 0x9E3779B97F4A7C15ULL ^ 0x51325354454D4F53ULL; }

static struct fiemap *getmap(int fd)
{
	struct fiemap *m = calloc(1, sizeof(*m) + MAXEXT * sizeof(struct fiemap_extent));
	if (!m) die("memory");
	m->fm_length = FIEMAP_MAX_OFFSET; m->fm_flags = FIEMAP_FLAG_SYNC; m->fm_extent_count = MAXEXT;
	if (ioctl(fd, FS_IOC_FIEMAP, m)) die("FIEMAP");
	errno = 0;
	if (!m->fm_mapped_extents || !(m->fm_extents[m->fm_mapped_extents - 1].fe_flags & FIEMAP_EXTENT_LAST)) die("incomplete block map");
	return m;
}

static void print(int fd)
{
	uint32_t pin = 0; int r = ioctl(fd, GET_PIN, &pin);
	printf("pinned: %s (blocked moves: %u)\n", r < 0 ? "NO" : "yes", pin);
	struct fiemap *m = getmap(fd);
	for (unsigned i = 0; i < m->fm_mapped_extents; i++) {
		struct fiemap_extent *e = &m->fm_extents[i];
		printf("extent %u file %llu dev %llu len %llu flags 0x%x\n", i, e->fe_logical, e->fe_physical, e->fe_length, e->fe_flags);
	}
}

// fixed size, so that it can be written into a prepared slot of the start-up RAM disk
static void export(int fd, const char *out)
{
	static char t[Q2MAP_SIZE]; uint32_t pin = 0; struct stat st; struct fiemap *m = getmap(fd); uint64_t next = 0; size_t n;
	errno = 0;
	if (ioctl(fd, GET_PIN, &pin) < 0) die("the file is no longer pinned, Quest OS may have moved it");
	if (pin > 1024) fprintf(stderr, "q2pin: warning: Quest OS tried to move this file %u times; it drops the pin after 2048\n", pin);
	if (fstat(fd, &st)) die("stat");
	n = snprintf(t, sizeof(t), "Q2MAP1 %llu %u\n", (unsigned long long)st.st_size, m->fm_mapped_extents);
	for (unsigned i = 0; i < m->fm_mapped_extents; i++) {
		struct fiemap_extent *e = &m->fm_extents[i];
		if (e->fe_logical != next || (e->fe_physical | e->fe_length) % 4096 || (e->fe_flags & ~(FIEMAP_EXTENT_LAST | FIEMAP_EXTENT_MERGED))) die("unusable block map");
		next += e->fe_length;
		n += snprintf(t + n, sizeof(t) - n, "%llu %llu\n", (unsigned long long)e->fe_physical, (unsigned long long)e->fe_length);
		if (n > sizeof(t) - 64) die("too many pieces");
	}
	if (next != (uint64_t)st.st_size) die("block map does not cover the file");
	snprintf(t + n, sizeof(t) - n, "END %016llx\n", (unsigned long long)q2map_hash(t, n));
	int o = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (o < 0 || write(o, t, sizeof(t)) != (ssize_t)sizeof(t) || fsync(o) || close(o)) die(out);
	printf("exported %u pieces, map %016llx\n", m->fm_mapped_extents, (unsigned long long)q2map_hash(t, n));
}

static void grow(const char *f, uint64_t mib)
{
	uint32_t pin = 0; struct stat st; struct statfs s; const char *why = 0;
	int fd = open(f, O_RDWR | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) || fstatfs(fd, &s)) die(f);
	uint64_t old = st.st_size, new = mib * MB;
	errno = 0;
	if ((unsigned)s.f_type != F2FS_MAGIC) die("not f2fs");
	if (ioctl(fd, GET_PIN, &pin) < 0) die("the file is not pinned");
	errno = 0;
	if (mib % 2 || old % (2 * MB)) die("size must be a multiple of 2 MiB");
	if (new == old) { printf("already %llu MiB\n", (unsigned long long)mib); return; }
	if (new < old) die("the file is already larger");
	if ((uint64_t)s.f_bavail * s.f_bsize < new - old + RESERVE) die("not enough free space");
	struct fiemap *a = getmap(fd), *b;
	memset(buf, 0, sizeof(buf));
	if (fallocate(fd, 0, old, new - old)) why = "allocate";
	for (uint64_t o = old; !why && o < new; o += MB) if (pwrite(fd, buf, MB, o) != (ssize_t)MB) why = "write";
	if (!why && fsync(fd)) why = "fsync";
	if (!why) {	// the old part must be exactly where it was; its last piece may have become longer
		b = getmap(fd); uint64_t next = 0;
		for (unsigned i = 0; i < b->fm_mapped_extents; i++) {
			struct fiemap_extent *e = &b->fm_extents[i], *q = &a->fm_extents[i];
			if (e->fe_logical != next || (e->fe_flags & ~(FIEMAP_EXTENT_LAST | FIEMAP_EXTENT_MERGED))) why = "unusable block map";
			if (i < a->fm_mapped_extents && (e->fe_logical != q->fe_logical || e->fe_physical != q->fe_physical || e->fe_length < q->fe_length)) why = "the old part moved";
			next += e->fe_length;
		}
		if (next != new) why = "block map does not cover the file";
	}
	if (why) { int e = errno; if (ftruncate(fd, old) || fsync(fd)) perror("q2pin: going back to the old size"); errno = e; die(why); }
	printf("GROWN %llu MiB, %u pieces\n", (unsigned long long)mib, b->fm_mapped_extents);
}

int main(int c, char **v)
{
	if (c == 4 && !strcmp(v[1], "grow")) { grow(v[2], strtoull(v[3], 0, 10)); return 0; }
	if (c == 4 && !strcmp(v[1], "create")) {
		uint64_t mib = strtoull(v[3], 0, 10); uint32_t one = 1; struct statfs s;
		int fd = open(v[2], O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0) die(v[2]);
		if (fstatfs(fd, &s)) die("statfs");
		const char *why = 0;
		errno = 0;
		if ((unsigned)s.f_type != F2FS_MAGIC) why = "not f2fs";
		else if (!mib || mib % 2) why = "size must be a multiple of 2 MiB";
		else if ((uint64_t)s.f_bavail * s.f_bsize < mib * MB + RESERVE) why = "not enough free space";
		else if (ioctl(fd, SET_PIN, &one) < 0) why = "pin";
		else if (fallocate(fd, 0, 0, mib * MB)) why = "allocate";
		for (uint64_t i = 0; !why && i < mib; i++) { pattern(i); if (pwrite(fd, buf, MB, i * MB) != (ssize_t)MB) why = "write"; }
		if (!why && fsync(fd)) why = "fsync";
		if (why) { int e = errno; unlink(v[2]); errno = e; die(why); }
		print(fd);
		return 0;
	}
	int fd = c >= 3 ? open(v[2], O_RDONLY | O_CLOEXEC) : -1;
	if (c == 3 && !strcmp(v[1], "map")) { if (fd < 0) die(v[2]); print(fd); return 0; }
	if (c == 4 && !strcmp(v[1], "export")) { if (fd < 0) die(v[2]); export(fd, v[3]); return 0; }
	if (c == 4 && !strcmp(v[1], "check")) {
		int d = open(v[3], O_RDONLY | O_CLOEXEC); if (fd < 0 || d < 0) die("open");
		struct fiemap *m = getmap(fd); uint64_t ok = 0, bad = 0; static uint64_t got[512];
		for (unsigned i = 0; i < m->fm_mapped_extents; i++) {
			struct fiemap_extent *e = &m->fm_extents[i];
			for (uint64_t o = 0; o < e->fe_length; o += 4096) {
				uint64_t p = e->fe_logical + o; pattern(p / MB);
				if (pread(d, got, 4096, e->fe_physical + o) != 4096) die("read device");
				if (memcmp(got, (char *)buf + p % MB, 4096)) bad++; else ok++;
			}
		}
		printf("blocks matching: %llu, different: %llu\n", (unsigned long long)ok, (unsigned long long)bad);
		return bad != 0;
	}
	fprintf(stderr, "usage: q2pin create FILE MIB | grow FILE MIB | map FILE | export FILE OUT | check FILE DEV\n"); return 2;
}

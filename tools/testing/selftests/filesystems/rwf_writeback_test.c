// SPDX-License-Identifier: GPL-2.0
/*
 * Public API tests for RWF_WRITEBACK buffered writes.
 *
 * Asynchronous early writeback dispatch happens in background flusher threads
 * and cannot be asserted deterministically from unprivileged userspace without
 * timing assumptions or tracepoints, so this suite verifies API validation,
 * data integrity, and page-cache retention across writeback completion.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include "../kselftest_harness.h"

#ifndef RWF_DSYNC
#define RWF_DSYNC		0x00000002
#endif
#ifndef RWF_SYNC
#define RWF_SYNC		0x00000004
#endif
#ifndef RWF_APPEND
#define RWF_APPEND		0x00000010
#endif
#ifndef RWF_DONTCACHE
#define RWF_DONTCACHE		0x00000080
#endif
#ifndef RWF_WRITEBACK
#define RWF_WRITEBACK		0x00000200
#endif

static void fill_pattern(unsigned char *buf, size_t len, unsigned char seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (unsigned char)((seed + i * 31) & 0xff);
}

static int check_pages_resident(int fd, size_t len, size_t page_size,
				size_t *resident_out)
{
	size_t nr_pages = len / page_size;
	unsigned char *vec;
	size_t resident = 0;
	void *map;
	size_t i;
	int ret = 0;

	map = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED)
		return -errno;

	vec = calloc(nr_pages, sizeof(*vec));
	if (!vec) {
		ret = -ENOMEM;
		goto out_unmap;
	}

	if (mincore(map, len, vec) < 0) {
		ret = -errno;
		goto out_free;
	}

	for (i = 0; i < nr_pages; i++) {
		if (vec[i] & 1)
			resident++;
	}
	*resident_out = resident;

out_free:
	free(vec);
out_unmap:
	munmap(map, len);
	return ret;
}

FIXTURE(rwf_writeback) {
	char path[256];
	int fd;
	size_t page_size;
};

FIXTURE_SETUP(rwf_writeback)
{
	const char *tmpdir = getenv("TMPDIR");
	unsigned char probe = 0x5a;
	struct iovec iov = {
		.iov_base = &probe,
		.iov_len = sizeof(probe),
	};
	long ps;
	ssize_t ret;
	int n;

	self->fd = -1;
	self->path[0] = '\0';

	ps = sysconf(_SC_PAGESIZE);
	ASSERT_GT(ps, 0);
	self->page_size = (size_t)ps;

	if (!tmpdir || !tmpdir[0])
		tmpdir = "/tmp";

	n = snprintf(self->path, sizeof(self->path),
		     "%s/rwf_writeback_test.XXXXXX", tmpdir);
	ASSERT_GT(n, 0);
	ASSERT_LT((size_t)n, sizeof(self->path));

	self->fd = mkstemp(self->path);
	ASSERT_GE(self->fd, 0);

	ret = pwritev2(self->fd, &iov, 1, 0, RWF_WRITEBACK);
	if (ret < 0 && errno == EOPNOTSUPP) {
		close(self->fd);
		self->fd = -1;
		unlink(self->path);
		self->path[0] = '\0';
		SKIP(return,
		     "RWF_WRITEBACK not supported on this kernel or filesystem");
	}

	ASSERT_EQ(ret, (ssize_t)sizeof(probe));
	ASSERT_EQ(ftruncate(self->fd, 0), 0);
}

FIXTURE_TEARDOWN(rwf_writeback)
{
	if (self->fd >= 0)
		close(self->fd);
	if (self->path[0])
		unlink(self->path);
}

TEST_F(rwf_writeback, buffered_write_and_readback)
{
	size_t large_len = 5 * 1024 * 1024 + 137;
	size_t unaligned_off = self->page_size + 13;
	size_t unaligned_len = self->page_size * 2 + 37;
	unsigned char *wbuf, *rbuf;
	struct iovec iov[3];
	struct stat st;
	ssize_t ret;

	wbuf = malloc(large_len);
	rbuf = malloc(large_len);
	ASSERT_NE(wbuf, NULL);
	ASSERT_NE(rbuf, NULL);

	/* Multi-page sequential buffered write */
	fill_pattern(wbuf, large_len, 0x11);
	iov[0].iov_base = wbuf;
	iov[0].iov_len = large_len;
	ret = pwritev2(self->fd, iov, 1, 0, RWF_WRITEBACK);
	ASSERT_EQ(ret, (ssize_t)large_len);

	ASSERT_EQ(fstat(self->fd, &st), 0);
	EXPECT_EQ((size_t)st.st_size, large_len);

	ret = pread(self->fd, rbuf, large_len, 0);
	ASSERT_EQ(ret, (ssize_t)large_len);
	EXPECT_EQ(memcmp(wbuf, rbuf, large_len), 0);

	/* Unaligned vectored write overwriting interior pages */
	fill_pattern(wbuf, unaligned_len, 0x73);
	iov[0].iov_base = wbuf;
	iov[0].iov_len = 19;
	iov[1].iov_base = wbuf + 19;
	iov[1].iov_len = self->page_size;
	iov[2].iov_base = wbuf + 19 + self->page_size;
	iov[2].iov_len = unaligned_len - 19 - self->page_size;

	ret = pwritev2(self->fd, iov, 3, unaligned_off, RWF_WRITEBACK);
	ASSERT_EQ(ret, (ssize_t)unaligned_len);

	ret = pread(self->fd, rbuf, unaligned_len, unaligned_off);
	ASSERT_EQ(ret, (ssize_t)unaligned_len);
	EXPECT_EQ(memcmp(wbuf, rbuf, unaligned_len), 0);

	free(rbuf);
	free(wbuf);
}

TEST_F(rwf_writeback, no_cache_eviction)
{
	size_t nr_pages = 64;
	size_t len = nr_pages * self->page_size;
	unsigned char *buf;
	struct iovec iov;
	size_t resident = 0;
	ssize_t ret;

	buf = malloc(len);
	ASSERT_NE(buf, NULL);
	fill_pattern(buf, len, 0x3c);

	iov.iov_base = buf;
	iov.iov_len = len;
	ret = pwritev2(self->fd, &iov, 1, 0, RWF_WRITEBACK);
	ASSERT_EQ(ret, (ssize_t)len);

	/* Pages should be resident immediately after buffered write */
	ASSERT_EQ(check_pages_resident(self->fd, len, self->page_size,
				       &resident), 0);
	EXPECT_EQ(resident, nr_pages);

	/*
	 * Force writeback completion; unlike RWF_DONTCACHE, RWF_WRITEBACK
	 * must not mark folios for dropbehind eviction.
	 */
	ASSERT_EQ(fsync(self->fd), 0);
	ASSERT_EQ(check_pages_resident(self->fd, len, self->page_size,
				       &resident), 0);
	EXPECT_EQ(resident, nr_pages);

	/* Overwrite existing cached pages and verify they stay resident */
	fill_pattern(buf, len, 0xa5);
	ret = pwritev2(self->fd, &iov, 1, 0, RWF_WRITEBACK);
	ASSERT_EQ(ret, (ssize_t)len);
	ASSERT_EQ(fsync(self->fd), 0);
	ASSERT_EQ(check_pages_resident(self->fd, len, self->page_size,
				       &resident), 0);
	EXPECT_EQ(resident, nr_pages);

	free(buf);
}

TEST_F(rwf_writeback, conflict_dontcache)
{
	unsigned char buf[64];
	struct iovec iov = {
		.iov_base = buf,
		.iov_len = sizeof(buf),
	};
	ssize_t ret;

	memset(buf, 0x42, sizeof(buf));
	ret = pwritev2(self->fd, &iov, 1, 0, RWF_WRITEBACK | RWF_DONTCACHE);
	EXPECT_EQ(ret, -1);
	EXPECT_EQ(errno, EINVAL);
}

TEST_F(rwf_writeback, read_rejected)
{
	unsigned char wbuf[64], rbuf[64];
	struct iovec iov = {
		.iov_base = rbuf,
		.iov_len = sizeof(rbuf),
	};
	ssize_t ret;

	memset(wbuf, 0x24, sizeof(wbuf));
	ASSERT_EQ(pwrite(self->fd, wbuf, sizeof(wbuf), 0),
		  (ssize_t)sizeof(wbuf));

	ret = preadv2(self->fd, &iov, 1, 0, RWF_WRITEBACK);
	EXPECT_EQ(ret, -1);
	EXPECT_EQ(errno, EOPNOTSUPP);
}

TEST_F(rwf_writeback, direct_io_rejected)
{
	void *buf = NULL;
	struct iovec iov;
	ssize_t ret;
	int dfd;

	dfd = open(self->path, O_RDWR | O_DIRECT | O_CLOEXEC);
	if (dfd < 0 && errno == EINVAL)
		SKIP(return, "O_DIRECT not supported on this filesystem");
	ASSERT_GE(dfd, 0);

	ASSERT_EQ(posix_memalign(&buf, self->page_size, self->page_size), 0);
	memset(buf, 0x55, self->page_size);

	iov.iov_base = buf;
	iov.iov_len = self->page_size;
	ret = pwritev2(dfd, &iov, 1, 0, RWF_WRITEBACK);
	EXPECT_EQ(ret, -1);
	EXPECT_EQ(errno, EOPNOTSUPP);

	free(buf);
	close(dfd);
}

TEST_F(rwf_writeback, unsupported_fd_rejected)
{
	unsigned char buf[64];
	struct iovec iov = {
		.iov_base = buf,
		.iov_len = sizeof(buf),
	};
	int pipefd[2];
	ssize_t ret;
	int mfd;

	memset(buf, 0x66, sizeof(buf));

	ASSERT_EQ(pipe2(pipefd, O_CLOEXEC), 0);
	ret = pwritev2(pipefd[1], &iov, 1, -1, RWF_WRITEBACK);
	EXPECT_EQ(ret, -1);
	EXPECT_EQ(errno, EOPNOTSUPP);
	close(pipefd[0]);
	close(pipefd[1]);

	mfd = memfd_create("rwf_writeback_test", MFD_CLOEXEC);
	if (mfd >= 0) {
		ret = pwritev2(mfd, &iov, 1, 0, RWF_WRITEBACK);
		EXPECT_EQ(ret, -1);
		EXPECT_EQ(errno, EOPNOTSUPP);
		close(mfd);
	}
}

TEST_F(rwf_writeback, compatible_flags)
{
	unsigned char buf[128], rbuf[128];
	struct iovec iov = {
		.iov_base = buf,
		.iov_len = sizeof(buf),
	};
	struct stat st;
	ssize_t ret;

	fill_pattern(buf, sizeof(buf), 0x10);
	ret = pwritev2(self->fd, &iov, 1, 0, RWF_WRITEBACK | RWF_DSYNC);
	ASSERT_EQ(ret, (ssize_t)sizeof(buf));

	fill_pattern(buf, sizeof(buf), 0x20);
	ret = pwritev2(self->fd, &iov, 1, -1, RWF_WRITEBACK | RWF_APPEND);
	ASSERT_EQ(ret, (ssize_t)sizeof(buf));

	fill_pattern(buf, sizeof(buf), 0x30);
	ret = pwritev2(self->fd, &iov, 1, -1,
		       RWF_WRITEBACK | RWF_APPEND | RWF_SYNC);
	ASSERT_EQ(ret, (ssize_t)sizeof(buf));

	ASSERT_EQ(fstat(self->fd, &st), 0);
	EXPECT_EQ((size_t)st.st_size, sizeof(buf) * 3);

	ASSERT_EQ(pread(self->fd, rbuf, sizeof(rbuf), sizeof(buf) * 2),
		  (ssize_t)sizeof(rbuf));
	EXPECT_EQ(memcmp(buf, rbuf, sizeof(buf)), 0);
}

TEST_HARNESS_MAIN

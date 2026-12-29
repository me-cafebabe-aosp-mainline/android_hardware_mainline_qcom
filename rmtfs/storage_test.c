/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rmtfs.h"

#define SECTORS 16
#define PARTITION_SIZE (SECTORS * SECTOR_SIZE)
#define NODE 1
#define MODEM_PATH "/boot/modem_fs1"

#define CHECK(cond) check(!!(cond), #cond, __LINE__)

static char root[PATH_MAX];
static char partition[PATH_MAX + 16];
static char copies[PATH_MAX + 16];
static char copy[PATH_MAX + 32];
static int failures;

static void check(int ok, const char *what, int line)
{
	if (!ok) {
		fprintf(stderr, "FAIL line %d: %s\n", line, what);
		failures++;
	}
}

static void fill_file(const char *path, int value, size_t size)
{
	char sector[SECTOR_SIZE];
	size_t done;
	int fd;

	memset(sector, value, sizeof(sector));
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		exit(2);
	for (done = 0; done < size; done += sizeof(sector)) {
		if (write(fd, sector, sizeof(sector)) != sizeof(sector))
			exit(2);
	}
	close(fd);
}

/* How many bytes of `value` the file holds, or -1 if it is not there */
static long count_in_file(const char *path, int value)
{
	long count = 0;
	char byte;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	while (read(fd, &byte, 1) == 1)
		count += byte == value;
	close(fd);

	return count;
}

static long file_size(const char *path)
{
	struct stat st;

	return stat(path, &st) ? -1 : (long)st.st_size;
}

/* A partition full of 'A', and an empty directory for the copies */
static void setup(const char *name)
{
	const char *tmp = getenv("TMPDIR");

	snprintf(root, sizeof(root), "%s/rmtfs-%s-XXXXXX", tmp ? tmp : "/tmp", name);
	if (!mkdtemp(root))
		exit(2);
	snprintf(partition, sizeof(partition), "%s/modemst1", root);
	snprintf(copies, sizeof(copies), "%s/copies", root);
	snprintf(copy, sizeof(copy), "%s/modemst1", copies);
	fill_file(partition, 'A', PARTITION_SIZE);
	if (mkdir(copies, 0700))
		exit(2);
}

static void teardown(void)
{
	char leftover[PATH_MAX + 64];

	storage_exit();
	snprintf(leftover, sizeof(leftover), "%s.tmp", copy);
	unlink(leftover);
	unlink(copy);
	rmdir(copies);
	unlink(partition);
	rmdir(root);
}

/* As `-o <root> -P -C <copies>`, without -r */
static struct rmtfd *start(void)
{
	storage_init(root, false, true);
	storage_keep_copies(copies);

	return storage_open(NODE, MODEM_PATH, "");
}

static void write_sector(struct rmtfd *rmtfd, int sector, int value)
{
	char buf[SECTOR_SIZE];

	memset(buf, value, sizeof(buf));
	CHECK(storage_pwrite(rmtfd, buf, sizeof(buf), sector * SECTOR_SIZE) == SECTOR_SIZE);
	CHECK(storage_sync(rmtfd) == 0);
}

static int read_sector(struct rmtfd *rmtfd, int sector)
{
	char buf[SECTOR_SIZE] = {};

	storage_pread(rmtfd, buf, sizeof(buf), sector * SECTOR_SIZE);

	return buf[0];
}

static void test_writes_go_to_the_copy(void)
{
	struct rmtfd *rmtfd;

	setup("write");
	rmtfd = start();
	CHECK(rmtfd);
	CHECK(read_sector(rmtfd, 0) == 'A');
	write_sector(rmtfd, 0, 'B');

	CHECK(count_in_file(copy, 'B') == SECTOR_SIZE);
	CHECK(file_size(copy) == PARTITION_SIZE);
	CHECK(count_in_file(partition, 'A') == PARTITION_SIZE);
	teardown();
}

static void test_the_copy_is_read_after_a_restart(void)
{
	struct rmtfd *rmtfd;

	setup("restart");
	write_sector(start(), 0, 'B');
	storage_exit();

	rmtfd = start();
	CHECK(read_sector(rmtfd, 0) == 'B');
	CHECK(read_sector(rmtfd, 1) == 'A');
	CHECK(count_in_file(partition, 'A') == PARTITION_SIZE);
	teardown();
}

static void test_a_copy_does_not_grow(void)
{
	char buf[SECTOR_SIZE] = {};
	struct rmtfd *rmtfd;

	setup("grow");
	rmtfd = start();

	CHECK(storage_pwrite(rmtfd, buf, sizeof(buf), PARTITION_SIZE) < 0);
	CHECK(file_size(copy) == PARTITION_SIZE);
	teardown();
}

static void test_a_half_made_copy_is_made_again(void)
{
	char leftover[PATH_MAX + 64];
	struct rmtfd *rmtfd;

	setup("leftover");
	snprintf(leftover, sizeof(leftover), "%s.tmp", copy);
	fill_file(leftover, 'X', SECTOR_SIZE);
	rmtfd = start();

	CHECK(read_sector(rmtfd, 0) == 'A');
	CHECK(file_size(copy) == PARTITION_SIZE);
	CHECK(file_size(leftover) == -1);
	teardown();
}

static void test_an_empty_copy_is_not_used(void)
{
	struct rmtfd *rmtfd;

	setup("empty");
	fill_file(copy, 0, 0);
	rmtfd = start();

	CHECK(read_sector(rmtfd, 0) == 'A');
	write_sector(rmtfd, 0, 'B');
	CHECK(count_in_file(partition, 'A') == PARTITION_SIZE);
	teardown();
}

static void test_without_a_copy_the_partition_is_still_not_written(void)
{
	struct rmtfd *rmtfd;

	setup("nodir");
	rmdir(copies);
	rmtfd = start();
	CHECK(rmtfd);
	write_sector(rmtfd, 0, 'B');

	CHECK(read_sector(rmtfd, 0) == 'B');
	CHECK(count_in_file(partition, 'A') == PARTITION_SIZE);
	teardown();
}

int main(void)
{
	test_writes_go_to_the_copy();
	test_the_copy_is_read_after_a_restart();
	test_a_copy_does_not_grow();
	test_a_half_made_copy_is_made_again();
	test_an_empty_copy_is_not_used();
	test_without_a_copy_the_partition_is_still_not_written();

	if (failures) {
		fprintf(stderr, "%d checks failed\n", failures);
		return 1;
	}
	puts("all checks passed");

	return 0;
}

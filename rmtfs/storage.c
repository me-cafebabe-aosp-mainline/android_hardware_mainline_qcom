#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "rmtfs.h"

#define MAX_CALLERS 10
#define MAX_FILES 4
#define STORAGE_MAX_SIZE (16 * 1024 * 1024)

#define BY_PARTLABEL_PATH "/dev/disk/by-partlabel"

#define MIN(x, y) ((x) < (y) ? (x) : (y))

struct partition {
	const char *path;
	const char *actual;
	const char *partlabel;
	bool whole_file;
};

struct rmtfd {
	unsigned id;
	unsigned node;
	int fd;
	/* What a copy may hold, 0 if the file behind fd sets its own limit */
	size_t size;
	unsigned dev_error;
	const struct partition *partition;

	void *shadow_buf;
	size_t shadow_len;
};

static const char *storage_dir = "/boot";
static int storage_read_only;
static int storage_use_partitions;
static const char *storage_copy_dir;

static const struct partition partition_table[] = {
	{ "/boot/modem_fs1", "modem_fs1", "modemst1" },
	{ "/boot/modem_fs2", "modem_fs2", "modemst2" },
	{ "/boot/modem_fsc", "modem_fsc", "fsc" },
	{ "/boot/modem_fsg", "modem_fsg", "fsg" },
	{ "/boot/modem_study", "modem_study", "study" },
	{ "/boot/modem_tunning", "modem_tunning", "tunning" },
	{ "/boot/modem_tng", "modem_tng", "tunning" },
	{}
};

static struct rmtfd rmtfds[MAX_CALLERS];

/* Files added by path, on top of the table above */
static struct partition files[MAX_FILES + 1];

static int storage_populate_shadow_buf(struct rmtfd *rmtfd, const char *file);

int storage_init(const char *storage_root, bool read_only, bool use_partitions)
{
	int i;

	if (storage_root)
		storage_dir = storage_root;

	if (use_partitions) {
		if (!storage_root)
			storage_dir = BY_PARTLABEL_PATH;
		storage_use_partitions = true;
	}

	storage_read_only = read_only;

	for (i = 0; i < MAX_CALLERS; i++) {
		rmtfds[i].id = i;
		rmtfds[i].fd = -1;
		rmtfds[i].shadow_buf = NULL;
	}

	return 0;
}

/*
 * Keeps what the modem writes in copies of the storage in `dir`. The storage
 * itself is then only read.
 */
void storage_keep_copies(const char *dir)
{
	storage_copy_dir = dir;
}

/* Takes "<rmtfs path>=<file>" and keeps pointing into it */
int storage_add_file(char *spec)
{
	char *file = strchr(spec, '=');
	int i;

	if (!file || file == spec || !file[1])
		return -EINVAL;

	for (i = 0; i < MAX_FILES && files[i].path; i++)
		;
	if (i == MAX_FILES)
		return -ENOSPC;

	*file++ = '\0';
	files[i].path = spec;
	files[i].actual = file;
	files[i].whole_file = true;

	return 0;
}

static int storage_sync_dir(const char *dir)
{
	int ret;
	int fd;

	fd = open(dir, O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		return -1;
	ret = fsync(fd);
	close(fd);

	return ret;
}

/* Copies all of `source` to `path`, which appears only once it is complete */
static int storage_make_copy(const char *source, const char *path)
{
	char tmp[PATH_MAX];
	char buf[4096];
	int saved_errno;
	int ret = -1;
	ssize_t n;
	int out;
	int in;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);

	in = open(source, O_RDONLY);
	if (in < 0)
		return -1;

	out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (out < 0)
		goto err_close_in;

	while ((n = read(in, buf, sizeof(buf))) > 0) {
		errno = ENOSPC;
		if (write(out, buf, n) != n)
			goto err_unlink;
	}

	if (n < 0 || fsync(out) || rename(tmp, path))
		goto err_unlink;

	ret = storage_sync_dir(storage_copy_dir);

err_unlink:
	saved_errno = errno;
	if (ret)
		unlink(tmp);
	close(out);
	errno = saved_errno;
err_close_in:
	saved_errno = errno;
	close(in);
	errno = saved_errno;

	return ret;
}

/*
 * Opens the copy of `source` that takes the modem's writes, making it first if
 * there is none.
 */
static int storage_open_copy(struct rmtfd *rmtfd, const char *source)
{
	const char *name = strrchr(source, '/');
	char path[PATH_MAX];
	off_t size;
	int fd;

	snprintf(path, sizeof(path), "%s/%s", storage_copy_dir, name ? name + 1 : source);

	fd = open(path, O_RDWR);
	if (fd < 0) {
		if (errno != ENOENT || storage_make_copy(source, path))
			return -1;
		fd = open(path, O_RDWR);
		if (fd < 0)
			return -1;
	}

	size = lseek(fd, 0, SEEK_END);
	/* Nothing to serve from: the storage itself is better */
	if (size <= 0) {
		close(fd);
		errno = ENODATA;
		return -1;
	}

	rmtfd->fd = fd;
	rmtfd->size = size;
	rmtfd->shadow_len = 0;

	return 0;
}

static int fd_open(struct rmtfd *rmtfd, const char *fspath, const struct partition *part)
{
	int copy_errno = 0;
	int saved_errno;
	int ret;
	int fd;

	if (storage_copy_dir) {
		if (!storage_open_copy(rmtfd, fspath))
			return 0;
		copy_errno = errno;
	}

	/* With copies the storage is never written, even if one cannot be made */
	if (!storage_read_only && !storage_copy_dir) {
		fd = open(fspath, O_RDWR);
		if (fd < 0) {
			saved_errno = errno;
			fprintf(stderr, "[storage] failed to open '%s' (requested '%s'): %s\n",
					fspath, part->path, strerror(saved_errno));
			return saved_errno;
		}
		rmtfd->fd = fd;
		rmtfd->size = 0;
		rmtfd->shadow_len = 0;
	} else {
		ret = storage_populate_shadow_buf(rmtfd, fspath);
		if (ret < 0) {
			saved_errno = errno;
			fprintf(stderr, "[storage] failed to open '%s' (requested '%s'): %s\n",
					fspath, part->path, strerror(saved_errno));
			return saved_errno;
		}
		if (storage_copy_dir)
			fprintf(stderr, "[storage] no copy of '%s' in '%s', writes to it last until reboot: %s\n",
					fspath, storage_copy_dir, strerror(copy_errno));
	}

	return 0;
}

struct rmtfd *storage_open(unsigned node, const char *path, const char *slot_suffix)
{
	char *fspath;
	const struct partition *part;
	struct rmtfd *rmtfd = NULL;
	const char *file;
	size_t pathlen;
	int ret;
	int i;

	for (part = partition_table; part->path; part++) {
		if (strcmp(part->path, path) == 0)
			goto found;
	}

	for (part = files; part->path; part++) {
		if (strcmp(part->path, path) == 0)
			goto found;
	}

	fprintf(stderr, "[RMTFS storage] request for unknown partition '%s', rejecting\n", path);
	return NULL;

found:
	/* Check if this node already has the requested path open */
	for (i = 0; i < MAX_CALLERS; i++) {
		if ((rmtfds[i].fd != -1 || rmtfds[i].shadow_buf) &&
		    rmtfds[i].node == node &&
		    rmtfds[i].partition == part)
			return &rmtfds[i];
	}

	for (i = 0; i < MAX_CALLERS; i++) {
		if (rmtfds[i].fd == -1 && !rmtfds[i].shadow_buf) {
			rmtfd = &rmtfds[i];
			break;
		}
	}
	if (!rmtfd) {
		fprintf(stderr, "[storage] out of free rmtfd handles\n");
		return NULL;
	}

	/* An added file is only ever read, whatever -r says */
	if (part->whole_file) {
		if (storage_populate_shadow_buf(rmtfd, part->actual) < 0) {
			fprintf(stderr, "[storage] failed to open '%s' (requested '%s'): %s\n",
					part->actual, part->path, strerror(errno));
			return NULL;
		}
		goto opened;
	}

	if (storage_use_partitions)
		file = part->partlabel;
	else
		file = part->actual;

	pathlen = strlen(storage_dir) + strlen(file) + 2 + strnlen(slot_suffix, SLOT_SUFFIX_LEN);
	fspath = alloca(pathlen);
	snprintf(fspath, pathlen, "%s/%s", storage_dir, file);
	ret = fd_open(rmtfd, fspath, part);
	if (ret) {
		/* Try again with the slot suffix before giving up */
		if (!slot_suffix)
			return NULL;

		snprintf(fspath, pathlen, "%s/%s%s", storage_dir, file, slot_suffix);
		ret = fd_open(rmtfd, fspath, part);
		if (ret)
			return NULL;
	}

opened:
	rmtfd->node = node;
	rmtfd->partition = part;

	return rmtfd;
}

void storage_close(struct rmtfd *rmtfd)
{
	if (rmtfd->fd >= 0) {
		close(rmtfd->fd);
		rmtfd->fd = -1;
	}

	free(rmtfd->shadow_buf);
	rmtfd->shadow_buf = NULL;
	rmtfd->shadow_len = 0;

	rmtfd->partition = NULL;
}

struct rmtfd *storage_get(unsigned node, int caller_id)
{
	struct rmtfd *rmtfd;

	if (caller_id >= MAX_CALLERS)
		return NULL;

	rmtfd = &rmtfds[caller_id];
	if (rmtfd->node != node)
		return NULL;

	return rmtfd;
}

int storage_get_caller_id(const struct rmtfd *rmtfd)
{
	return rmtfd->id;
}

int storage_get_error(const struct rmtfd *rmtfd)
{
	return rmtfd->dev_error;
}

void storage_exit(void)
{
	int i;

	for (i = 0; i < MAX_CALLERS; i++)
		storage_close(&rmtfds[i]);
}

ssize_t storage_pread(const struct rmtfd *rmtfd, void *buf, size_t nbyte, off_t offset)
{
	ssize_t n;

	if (rmtfd->fd >= 0) {
		n = pread(rmtfd->fd, buf, nbyte, offset);
	} else {
		n = MIN((ssize_t)nbyte, (ssize_t)rmtfd->shadow_len - offset);
		if (n > 0)
			memcpy(buf, (char*)rmtfd->shadow_buf + offset, n);
		else
			n = 0;
	}

	if (n < nbyte)
		memset((char*)buf + n, 0, nbyte - n);

	return nbyte;
}

ssize_t storage_pwrite(struct rmtfd *rmtfd, const void *buf, size_t nbyte, off_t offset)
{
	size_t new_len = offset + nbyte;
	void *new_buf;

	if (rmtfd->fd >= 0) {
		/* A copy takes what its partition would: nothing past its end */
		if (rmtfd->size && new_len > rmtfd->size) {
			errno = ENOSPC;
			return -1;
		}
		return pwrite(rmtfd->fd, buf, nbyte, offset);
	}

	if (new_len >= STORAGE_MAX_SIZE) {
		fprintf(stderr, "write to %zd bytes exceededs max size\n", new_len);
		errno = -EINVAL;
		return -1;
	}

	if (new_len > rmtfd->shadow_len) {
		new_buf = realloc(rmtfd->shadow_buf, new_len);
		if (!new_buf) {
			errno = -ENOMEM;
			return -1;
		}

		rmtfd->shadow_buf = new_buf;
		rmtfd->shadow_len = new_len;
	}

	memcpy((char*)rmtfd->shadow_buf + offset, buf, nbyte);

	return nbyte;
}

int storage_sync(struct rmtfd *rmtfd)
{
	/* With no file behind it, what was written is only in memory */
	if (rmtfd->fd < 0)
		return 0;

	return fdatasync(rmtfd->fd);
}

/* How much an added file holds, and 0 for anything else */
size_t storage_whole_file_sectors(const struct rmtfd *rmtfd)
{
	if (!rmtfd->partition || !rmtfd->partition->whole_file)
		return 0;

	return (rmtfd->shadow_len + SECTOR_SIZE - 1) / SECTOR_SIZE;
}

static int storage_populate_shadow_buf(struct rmtfd *rmtfd, const char *file)
{
	ssize_t len;
	ssize_t n;
	void *buf;
	int ret;
	int fd;

	fd = open(file, O_RDONLY);
	if (fd < 0)
		return -1;

	len = lseek(fd, 0, SEEK_END);
	if (len < 0) {
		ret = -1;
		goto err_close_fd;
	}

	lseek(fd, 0, SEEK_SET);

	buf = calloc(1, len);
	if (!buf) {
		ret = -1;
		goto err_close_fd;
	}

	n = read(fd, buf, len);
	if (n < 0) {
		ret = -1;
		goto err_close_fd;
	}

	rmtfd->shadow_buf = buf;
	rmtfd->shadow_len = n;

	ret = 0;

err_close_fd:
	close(fd);

	return ret;
}

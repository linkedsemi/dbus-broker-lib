/* System compatibility implementations for dbus-broker on Zephyr */

/* Must include Zephyr headers first to avoid type conflicts */
#include <zephyr/kernel.h>
#include <zephyr/fs/fs.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/unistd.h>
#include <zephyr/posix/fcntl.h>
#include <zephyr/posix/signal.h>
#include <zephyr/sys/fdtable.h>

#ifndef MAP_FIXED
#define MAP_FIXED 0x4 /* Zephyr value, see zephyr/posix/sys/mman.h */
#endif

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include "dbus_broker_zephyr_compat.h"

/* Definition of program_invocation_short_name - only if not already defined */
#ifndef program_invocation_short_name
char *program_invocation_short_name = "dbus-broker";
#endif

/* readlinkat implementation - minimal for Zephyr */
ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz)
{
    ARG_UNUSED(dirfd);
    ARG_UNUSED(pathname);
    ARG_UNUSED(buf);
    ARG_UNUSED(bufsiz);
    
    errno = ENOTSUP;
    return -1;
}

/* pipe2 implementation - not supported in Zephyr */
int pipe2(int pipefd[2], int flags)
{
    ARG_UNUSED(pipefd);
    ARG_UNUSED(flags);
    
    errno = ENOTSUP;
    return -1;
}

/* accept4 implementation - fallback to accept */
int accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
    int fd = accept(sockfd, addr, addrlen);
    if (fd < 0) {
        return -1;
    }
    
    /* Set close-on-exec flag if requested */
    if (flags & SOCK_CLOEXEC) {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }

    /*
     * Honor SOCK_NONBLOCK. dbus-broker is a single-threaded event
     * loop and strictly requires all peer fds to be non-blocking:
     * dropping this flag lets a slow client (full recv pipe) block
     * the broker in a write, stalling AUTH handshakes of every other
     * peer ("Bus not ready" timeouts on connect).
     */
    if (flags & SOCK_NONBLOCK) {
        int fl = fcntl(fd, F_GETFL, 0);

        if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
            close(fd);
            return -1;
        }
    }
    
    return fd;
}

/*
 * memfd_create implementation for Zephyr.
 *
 * On Linux, memfd_create creates an anonymous, memory-backed file and returns
 * a file descriptor. This Zephyr port provides the same semantics using a
 * kernel-allocated buffer exposed through a custom fdtable vtable, so the
 * standard POSIX operations used by dbus-broker (ftruncate, mmap, read/write,
 * fstat, close) all work. Cross-process fd passing (SCM_RIGHTS) is not
 * supported in this Zephyr port, which is fine because the BMC runs as a
 * single process and there is nothing to pass the fd to.
 */
struct memfd_obj {
	uint8_t *mem;
	size_t size;
};

static ssize_t memfd_read(void *obj, void *buf, size_t sz, size_t offset)
{
	struct memfd_obj *mfd = obj;

	if (offset >= mfd->size) {
		return 0;
	}
	sz = MIN(sz, mfd->size - offset);
	if (sz > 0) {
		memcpy(buf, &mfd->mem[offset], sz);
	}
	return sz;
}

static ssize_t memfd_write(void *obj, const void *buf, size_t sz, size_t offset)
{
	struct memfd_obj *mfd = obj;

	if (offset >= mfd->size) {
		return 0;
	}
	sz = MIN(sz, mfd->size - offset);
	if (sz > 0) {
		memcpy(&mfd->mem[offset], buf, sz);
	}
	return sz;
}

static off_t memfd_lseek(void *obj, off_t offset, int whence, size_t cur)
{
	struct memfd_obj *mfd = obj;
	size_t addend;

	switch (whence) {
	case SEEK_SET:
		addend = 0;
		break;
	case SEEK_CUR:
		addend = cur;
		break;
	case SEEK_END:
		addend = mfd->size;
		break;
	default:
		errno = EINVAL;
		return -1;
	}

	offset += (off_t)addend;
	if (offset < 0) {
		errno = EINVAL;
		return -1;
	}
	return offset;
}

static int memfd_ftruncate(struct memfd_obj *mfd, off_t length)
{
	uint8_t *new_mem;

	if (length < 0) {
		errno = EINVAL;
		return -1;
	}
	if ((size_t)length == mfd->size) {
		return 0;
	}

	new_mem = k_calloc(1, length ? (size_t)length : 1);
	if (new_mem == NULL) {
		errno = ENOMEM;
		return -1;
	}
	if (mfd->mem != NULL) {
		memcpy(new_mem, mfd->mem, MIN(mfd->size, (size_t)length));
		k_free(mfd->mem);
	}
	mfd->mem = new_mem;
	mfd->size = (size_t)length;
	return 0;
}

static int memfd_fstat(struct memfd_obj *mfd, struct stat *st)
{
	*st = (struct stat){0};
	st->st_mode = ZVFS_MODE_IFREG;
	st->st_size = mfd->size;
	return 0;
}

static int memfd_mmap(struct memfd_obj *mfd, void *addr, size_t len, int prot,
		     int flags, off_t off, void **virt)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(prot);

	if ((len == 0) || (off < 0) || ((flags & MAP_FIXED) != 0) ||
	    ((len + off) > mfd->size)) {
		errno = EINVAL;
		return -1;
	}

	/*
	 * The buffer is already resident in our address space, so just hand back
	 * a direct pointer to it. No MMU remapping required (works with and
	 * without CONFIG_MMU).
	 */
	*virt = mfd->mem + off;
	return 0;
}

static int memfd_close(void *obj)
{
	struct memfd_obj *mfd = obj;

	if (mfd->mem != NULL) {
		k_free(mfd->mem);
	}
	k_free(mfd);
	return 0;
}

static int memfd_ioctl(void *obj, unsigned int request, va_list args)
{
	struct memfd_obj *mfd = obj;

	switch (request) {
	case ZFD_IOCTL_LSEEK: {
		off_t offset = va_arg(args, off_t);
		int whence = va_arg(args, int);
		size_t cur = va_arg(args, size_t);

		return memfd_lseek(mfd, offset, whence, cur);
	}
	case ZFD_IOCTL_MMAP: {
		void *addr = va_arg(args, void *);
		size_t len = va_arg(args, size_t);
		int prot = va_arg(args, int);
		int flags = va_arg(args, int);
		off_t off = va_arg(args, off_t);
		void **maddr = va_arg(args, void **);

		return memfd_mmap(mfd, addr, len, prot, flags, off, maddr);
	}
	case ZFD_IOCTL_STAT: {
		struct stat *st = va_arg(args, struct stat *);

		return memfd_fstat(mfd, st);
	}
	case ZFD_IOCTL_TRUNCATE: {
		off_t length = va_arg(args, off_t);

		return memfd_ftruncate(mfd, length);
	}
	default:
		errno = ENOTSUP;
		return -1;
	}

	return 0;
}

static const struct fd_op_vtable memfd_vtable = {
	.read_offs = memfd_read,
	.write_offs = memfd_write,
	.close = memfd_close,
	.ioctl = memfd_ioctl,
};

int memfd_create(const char *name, unsigned int flags)
{
	int fd;
	struct memfd_obj *mfd;

	ARG_UNUSED(name);
	ARG_UNUSED(flags);

	mfd = k_calloc(1, sizeof(*mfd));
	if (mfd == NULL) {
		errno = ENOMEM;
		return -1;
	}

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		k_free(mfd);
		errno = EMFILE;
		return -1;
	}

	zvfs_finalize_typed_fd(fd, mfd, &memfd_vtable, ZVFS_MODE_IFREG);

	return fd;
}

/* Skip mmap/munmap implementation - Zephyr provides these */

/* epoll implementation - not supported, return errors */
int epoll_create1(int flags)
{
    ARG_UNUSED(flags);
    
    errno = ENOTSUP;
    return -1;
}

int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
    ARG_UNUSED(epfd);
    ARG_UNUSED(op);
    ARG_UNUSED(fd);
    ARG_UNUSED(event);
    
    errno = ENOTSUP;
    return -1;
}

int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout)
{
    ARG_UNUSED(epfd);
    ARG_UNUSED(events);
    ARG_UNUSED(maxevents);
    ARG_UNUSED(timeout);
    
    errno = ENOTSUP;
    return -1;
}

/* User/group operations - not supported in Zephyr */
int setgroups(size_t size, const gid_t *list)
{
    ARG_UNUSED(size);
    ARG_UNUSED(list);
    errno = ENOTSUP;
    return -1;
}

int setgid(gid_t gid)
{
    ARG_UNUSED(gid);
    errno = ENOTSUP;
    return -1;
}

int setuid(uid_t uid)
{
    ARG_UNUSED(uid);
    errno = ENOTSUP;
    return -1;
}

/* Skip getuid/getgid/getpid/geteuid/getegid implementation - Zephyr/basu provide these */

/* Skip usleep/clock_gettime/fcntl implementation - Zephyr provides these */

/* k_thread_get_id implementation */
int k_thread_get_id(const void *thread)
{
    return (int)(uintptr_t)thread;
}

/* c-stdaux compatibility functions */
int c_close(int fd)
{
    return close(fd);
}

void c_closep(int *fdp)
{
    if (fdp && *fdp >= 0) {
        close(*fdp);
        *fdp = -1;
    }
}
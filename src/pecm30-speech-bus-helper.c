#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pecm30-speech-bus-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <linux/capability.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static long long deadline;
static pid_t parent_pid;

static long long
now_ms (void)
{
    struct timespec value;

    if (clock_gettime (CLOCK_MONOTONIC, &value) < 0)
        return -1;
    return (long long) value.tv_sec * 1000 + value.tv_nsec / 1000000;
}

static int
wait_socket (int descriptor, short events)
{
    struct pollfd items[2] = { { .fd = descriptor, .events = events },
                              { .fd = PECM30_BUS_CHANNEL_FD, .events = POLLIN | POLLRDHUP } };

    for (;;) {
        long long remaining = deadline - now_ms ();
        int result;

        if (remaining <= 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        result = poll (items, 2, (int) remaining);
        if (result > 0 && items[1].revents) {
            errno = ECANCELED;
            return -1;
        }
        if (result > 0)
            return 0;
        if (result == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (errno != EINTR)
            return -1;
    }
}

static int
send_bytes (int descriptor, const char *contents, size_t length)
{
    while (length) {
        ssize_t count = send (descriptor, contents, length, MSG_NOSIGNAL);

        if (count > 0) {
            contents += count;
            length -= (size_t) count;
        } else if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (wait_socket (descriptor, POLLOUT) < 0)
                return -1;
        } else {
            if (!count)
                errno = EPIPE;
            return -1;
        }
    }
    return 0;
}

static int
read_guid (int descriptor, char guid[33])
{
    char line[38] = { 0 };
    size_t position = 0;

    while (position < sizeof (line) - 1) {
        ssize_t count = recv (descriptor, line + position, 1, 0);

        if (count == 1) {
            position++;
            if (position > 1 && line[position - 2] == '\r' && line[position - 1] == '\n')
                break;
        } else if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
            if (wait_socket (descriptor, POLLIN) < 0)
                return -1;
        } else {
            if (!count)
                errno = EPIPE;
            return -1;
        }
    }
    if (position != 37 || memcmp (line, "OK ", 3) || memcmp (line + 35, "\r\n", 2)) {
        errno = EPROTO;
        return -1;
    }
    for (size_t index = 3; index < 35; index++) {
        char digit = line[index];

        if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f') ||
              (digit >= 'A' && digit <= 'F'))) {
            errno = EPROTO;
            return -1;
        }
    }
    memcpy (guid, line + 3, 32);
    guid[32] = 0;
    return 0;
}

static int
same_socket (const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino &&
        first->st_uid == second->st_uid && first->st_gid == second->st_gid && first->st_mode == second->st_mode;
}

static int
connect_user (uid_t uid, unsigned timeout, Pecm30BusPacket *packet)
{
    struct stat runtime, before, after;
    struct __user_cap_header_struct header = { .version = _LINUX_CAPABILITY_VERSION_3 };
    struct __user_cap_data_struct capabilities[2] = { { 0 } };
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    struct ucred peer, own;
    socklen_t peer_size = sizeof (peer);
    char decimal[16], request[64];
    union { struct cmsghdr alignment; unsigned char bytes[CMSG_SPACE (sizeof (own))]; } ancillary = { 0 };
    char initial = 0;
    struct iovec vector = { .iov_base = &initial, .iov_len = 1 };
    struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1, .msg_control = ancillary.bytes,
                             .msg_controllen = sizeof (ancillary.bytes) };
    struct cmsghdr *control;
    int descriptor = -1, result, failure;
    size_t length;

    deadline = now_ms () + timeout;
    if (fstat (PECM30_BUS_RUNTIME_FD, &runtime) < 0)
        return -1;
    if (!S_ISDIR (runtime.st_mode) || runtime.st_uid != uid || (runtime.st_mode & 07777) != 0700 ||
        !(fcntl (PECM30_BUS_RUNTIME_FD, F_GETFL) & O_PATH)) {
        errno = EPERM;
        return -1;
    }
    if (setgroups (0, NULL) < 0 || setresgid (runtime.st_gid, runtime.st_gid, runtime.st_gid) < 0 ||
        setresuid (uid, uid, uid) < 0 || prctl (PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 ||
        syscall (SYS_capset, &header, capabilities) < 0 || prctl (PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) < 0)
        return -1;
    if (getuid () != uid || geteuid () != uid || getgid () != runtime.st_gid || getegid () != runtime.st_gid) {
        errno = EPERM;
        return -1;
    }
    if (getppid () != parent_pid) {
        errno = ECANCELED;
        return -1;
    }
    if (fstatat (PECM30_BUS_RUNTIME_FD, "bus", &before, AT_SYMLINK_NOFOLLOW) < 0)
        return -1;
    if (!S_ISSOCK (before.st_mode) || before.st_uid != uid || before.st_gid != runtime.st_gid) {
        errno = EPERM;
        return -1;
    }
    descriptor = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (descriptor < 0)
        return -1;
    snprintf (address.sun_path, sizeof (address.sun_path), "/proc/self/fd/%d/bus", PECM30_BUS_RUNTIME_FD);
    result = connect (descriptor, (struct sockaddr *) &address, sizeof (address));
    if (result < 0 && errno == EINPROGRESS) {
        int socket_error = 0;
        socklen_t error_size = sizeof (socket_error);

        if (wait_socket (descriptor, POLLOUT) < 0 ||
            getsockopt (descriptor, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) < 0)
            goto failed;
        if (socket_error) {
            errno = socket_error;
            goto failed;
        }
    } else if (result < 0)
        goto failed;
    if (getsockopt (descriptor, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) < 0)
        goto failed;
    if (peer_size != sizeof (peer) || peer.uid != uid || peer.gid != runtime.st_gid || peer.pid <= 0) {
        errno = EPERM;
        goto failed;
    }
    own = (struct ucred) { .pid = getpid (), .uid = getuid (), .gid = getgid () };
    control = CMSG_FIRSTHDR (&message);
    control->cmsg_level = SOL_SOCKET;
    control->cmsg_type = SCM_CREDENTIALS;
    control->cmsg_len = CMSG_LEN (sizeof (own));
    memcpy (CMSG_DATA (control), &own, sizeof (own));
    for (;;) {
        ssize_t sent = sendmsg (descriptor, &message, MSG_NOSIGNAL);

        if (sent == 1)
            break;
        if (sent >= 0) {
            errno = EPROTO;
            goto failed;
        }
        if (errno != EINTR && errno != EAGAIN)
            goto failed;
        if (wait_socket (descriptor, POLLOUT) < 0)
            goto failed;
    }
    snprintf (decimal, sizeof (decimal), "%u", (unsigned) uid);
    memcpy (request, "AUTH EXTERNAL ", 14);
    length = 14;
    for (size_t index = 0; decimal[index]; index++) {
        static const char digits[] = "0123456789abcdef";
        unsigned char character = (unsigned char) decimal[index];

        request[length++] = digits[character >> 4];
        request[length++] = digits[character & 15];
    }
    memcpy (request + length, "\r\n", 2);
    if (send_bytes (descriptor, request, length + 2) < 0 || read_guid (descriptor, packet->guid) < 0 ||
        fstatat (PECM30_BUS_RUNTIME_FD, "bus", &after, AT_SYMLINK_NOFOLLOW) < 0)
        goto failed;
    if (!same_socket (&before, &after)) {
        errno = ESTALE;
        goto failed;
    }
    if (send_bytes (descriptor, "BEGIN\r\n", 7) < 0)
        goto failed;
    packet->uid = uid;
    packet->gid = runtime.st_gid;
    packet->peer_pid = (uint32_t) peer.pid;
    packet->runtime_device = (uint64_t) runtime.st_dev;
    packet->runtime_inode = (uint64_t) runtime.st_ino;
    return descriptor;

failed:
    failure = errno;
    close (descriptor);
    errno = failure;
    return -1;
}

static int
number (const char *text, unsigned long maximum, unsigned long *value)
{
    char *end = NULL;

    if (!text || !*text || *text < '0' || *text > '9')
        return -1;
    errno = 0;
    *value = strtoul (text, &end, 10);
    return errno || !end || *end || *value > maximum ? -1 : 0;
}

int
main (int argc, char **argv)
{
    Pecm30BusPacket packet = { .version = PECM30_BUS_PROTOCOL };
    unsigned long uid, timeout;
    union { struct cmsghdr alignment; unsigned char bytes[CMSG_SPACE (sizeof (int))]; } ancillary = { 0 };
    struct iovec vector = { .iov_base = &packet, .iov_len = sizeof (packet) };
    struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1 };
    int descriptor;
    ssize_t sent;

    if (argc != 4 || strcmp (argv[1], "--connect") || geteuid () ||
        number (argv[2], UINT_MAX - 1UL, &uid) || number (argv[3], 30000, &timeout) || timeout < 100)
        return 2;
    parent_pid = getppid ();
    close (PECM30_BUS_EXEC_FD);
    descriptor = connect_user ((uid_t) uid, (unsigned) timeout, &packet);
    if (descriptor < 0)
        packet.failure = errno ? (uint32_t) errno : EIO;
    else {
        struct cmsghdr *control;

        message.msg_control = ancillary.bytes;
        message.msg_controllen = sizeof (ancillary.bytes);
        control = CMSG_FIRSTHDR (&message);
        control->cmsg_level = SOL_SOCKET;
        control->cmsg_type = SCM_RIGHTS;
        control->cmsg_len = CMSG_LEN (sizeof (descriptor));
        memcpy (CMSG_DATA (control), &descriptor, sizeof (descriptor));
    }
    do {
        sent = sendmsg (PECM30_BUS_CHANNEL_FD, &message, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (descriptor >= 0)
        close (descriptor);
    close (PECM30_BUS_RUNTIME_FD);
    close (PECM30_BUS_CHANNEL_FD);
    return sent == sizeof (packet) ? 0 : 1;
}

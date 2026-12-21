#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pecm30-speech-bus.h"
#include "pecm30-speech-bus-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    GMainLoop *loop;
    GSubprocess *child;
    int channel;
    GSocket *socket;
    GDBusConnection *bus;
    GError *failure;
    gboolean completed;
} BusOperation;

static gboolean
bus_errno (GError **error, const gchar *operation)
{
    int saved = errno;

    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", operation, g_strerror (saved));
    return FALSE;
}

static gboolean
bus_invalid (GError **error, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, message);
    return FALSE;
}

static int
helper_open (const gchar *path, GError **error)
{
    g_auto(GStrv) components = NULL;
    int directory = -1, descriptor = -1;
    struct stat metadata;

    if (!path || path[0] != '/' || strlen (path) > 4096) {
        bus_invalid (error, "Speech bus helper requires an absolute trusted path");
        return -1;
    }
    components = g_strsplit (path + 1, "/", -1);
    directory = open ("/", O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) {
        bus_errno (error, "Open helper root");
        return -1;
    }
    for (guint index = 0; components[index]; index++) {
        gboolean last = components[index + 1] == NULL;

        if (fstat (directory, &metadata) < 0) {
            bus_errno (error, "Inspect helper directory");
            goto finished;
        }
        if (!*components[index] || !strcmp (components[index], ".") || !strcmp (components[index], "..") ||
            metadata.st_uid || (metadata.st_mode & 0022)) {
            bus_invalid (error, "Speech bus helper directory is not root-controlled");
            goto finished;
        }
        descriptor = openat (directory, components[index], O_CLOEXEC | O_NOFOLLOW |
                             (last ? O_RDONLY | O_NONBLOCK : O_PATH | O_DIRECTORY));
        if (descriptor < 0) {
            bus_errno (error, "Open pinned speech bus helper");
            goto finished;
        }
        if (last) {
            if (fstat (descriptor, &metadata) < 0) {
                bus_errno (error, "Inspect speech bus helper");
                goto finished;
            }
            if (!S_ISREG (metadata.st_mode) || metadata.st_uid || (metadata.st_mode & 06022) ||
                !(metadata.st_mode & 0100) || metadata.st_nlink != 1) {
                bus_invalid (error, "Speech bus helper is not a normal root-controlled executable");
                goto finished;
            }
            close (directory);
            return descriptor;
        }
        close (directory);
        directory = descriptor;
        descriptor = -1;
    }

finished:
    if (descriptor >= 0)
        close (descriptor);
    close (directory);
    return -1;
}

static gboolean
receive_packet (int channel, gint64 deadline, GCancellable *cancellable, Pecm30BusPacket *packet,
                int *descriptor, GError **error)
{
    int cancellation = cancellable ? g_cancellable_get_fd (cancellable) : -1;
    gboolean success = FALSE;

    *descriptor = -1;
    for (;;) {
        struct pollfd items[2] = { { .fd = channel, .events = POLLIN }, { .fd = cancellation, .events = POLLIN } };
        gint64 remaining = deadline - g_get_monotonic_time ();
        union { struct cmsghdr alignment; unsigned char bytes[CMSG_SPACE (sizeof (int) * 8)]; } ancillary = { 0 };
        struct iovec vector = { .iov_base = packet, .iov_len = sizeof (*packet) };
        struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1, .msg_control = ancillary.bytes,
                                 .msg_controllen = sizeof (ancillary.bytes) };
        ssize_t received;
        guint descriptors = 0;

        if (g_cancellable_set_error_if_cancelled (cancellable, error))
            break;
        if (remaining <= 0) {
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Speech bus authentication timed out");
            break;
        }
        int polled = poll (items, G_N_ELEMENTS (items), (int) MIN ((remaining + 999) / 1000, G_MAXINT));
        if (polled < 0 && errno == EINTR)
            continue;
        if (polled < 0) {
            bus_errno (error, "Wait for speech bus helper");
            break;
        }
        if (!polled || items[1].revents)
            continue;
        received = recvmsg (channel, &message, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        if (received < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (received < 0) {
            bus_errno (error, "Receive authenticated speech bus transport");
            break;
        }
        for (struct cmsghdr *control = CMSG_FIRSTHDR (&message); control; control = CMSG_NXTHDR (&message, control)) {
            if (control->cmsg_level == SOL_SOCKET && control->cmsg_type == SCM_RIGHTS && control->cmsg_len >= CMSG_LEN (0)) {
                size_t count = (control->cmsg_len - CMSG_LEN (0)) / sizeof (int);

                for (size_t index = 0; index < count; index++) {
                    int current;

                    memcpy (&current, CMSG_DATA (control) + index * sizeof (int), sizeof (current));
                    if (!descriptors)
                        *descriptor = current;
                    else
                        close (current);
                    descriptors++;
                }
            }
        }
        if (received != sizeof (*packet) || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
            packet->version != PECM30_BUS_PROTOCOL || packet->reserved || memcmp (packet->padding, "\0\0\0\0\0\0\0", 7) ||
            packet->failure > 4095 ||
            (packet->failure ? descriptors != 0 : descriptors != 1)) {
            bus_invalid (error, "Invalid authenticated speech bus receipt");
            break;
        }
        if (packet->failure) {
            g_set_error (error, G_IO_ERROR, g_io_error_from_errno ((int) packet->failure),
                         "Speech bus helper refused authentication: %s", g_strerror ((int) packet->failure));
            break;
        }
        success = TRUE;
        break;
    }
    if (cancellation >= 0)
        g_cancellable_release_fd (cancellable);
    if (!success && *descriptor >= 0) {
        close (*descriptor);
        *descriptor = -1;
    }
    return success;
}

static void
operation_abort (BusOperation *operation, GIOErrorEnum code)
{
    if (!operation->failure)
        operation->failure = g_error_new_literal (G_IO_ERROR, code, "Speech bus connection deadline or cancellation");
    if (operation->child && operation->channel >= 0)
        shutdown (operation->channel, SHUT_RDWR);
    if (operation->socket)
        g_socket_shutdown (operation->socket, TRUE, TRUE, NULL);
}

static gboolean
operation_expired (gpointer user_data)
{
    operation_abort (user_data, G_IO_ERROR_TIMED_OUT);
    return G_SOURCE_REMOVE;
}

static gboolean
operation_cancelled (GCancellable *cancellable, gpointer user_data)
{
    operation_abort (user_data, G_IO_ERROR_CANCELLED);
    return G_SOURCE_REMOVE;
}

static void
child_finished (GObject *source, GAsyncResult *result, gpointer user_data)
{
    BusOperation *operation = user_data;
    g_autoptr(GError) error = NULL;

    if (!g_subprocess_wait_check_finish (G_SUBPROCESS (source), result, &error) && !operation->failure)
        operation->failure = g_steal_pointer (&error);
    operation->completed = TRUE;
    g_main_loop_quit (operation->loop);
}

static void
bus_connected (GObject *source, GAsyncResult *result, gpointer user_data)
{
    BusOperation *operation = user_data;
    g_autoptr(GError) error = NULL;

    if (g_async_initable_init_finish (G_ASYNC_INITABLE (source), result, &error))
        operation->bus = g_object_ref (G_DBUS_CONNECTION (source));
    if (error && !operation->failure)
        operation->failure = g_steal_pointer (&error);
    operation->completed = TRUE;
    g_main_loop_quit (operation->loop);
}

static gboolean
wait_operation (BusOperation *operation, GMainContext *context, gint64 deadline, GCancellable *cancellable)
{
    gint64 remaining = deadline - g_get_monotonic_time ();
    GSource *timer = g_timeout_source_new ((guint) MAX (1, (remaining + 999) / 1000));
    GSource *cancel_source = cancellable ? g_cancellable_source_new (cancellable) : NULL;

    g_source_set_callback (timer, operation_expired, operation, NULL);
    g_source_attach (timer, context);
    if (cancel_source) {
        g_source_set_callback (cancel_source, G_SOURCE_FUNC (operation_cancelled), operation, NULL);
        g_source_attach (cancel_source, context);
    }
    if (remaining <= 0 || g_cancellable_is_cancelled (cancellable))
        operation_abort (operation, remaining <= 0 ? G_IO_ERROR_TIMED_OUT : G_IO_ERROR_CANCELLED);
    if (!operation->completed)
        g_main_loop_run (operation->loop);
    g_source_destroy (timer);
    g_source_unref (timer);
    if (cancel_source) {
        g_source_destroy (cancel_source);
        g_source_unref (cancel_source);
    }
    return operation->failure == NULL;
}

static gint
remaining_ms (gint64 deadline, GCancellable *cancellable, GError **error)
{
    gint64 remaining = deadline - g_get_monotonic_time ();

    if (g_cancellable_set_error_if_cancelled (cancellable, error))
        return -1;
    if (remaining <= 0) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Speech bus verification timed out");
        return -1;
    }
    return (gint) MAX (1, (remaining + 999) / 1000);
}

GSocketConnection *
pecm30_speech_bus_open_sync (int runtime_descriptor, guint32 uid, const gchar *helper, guint timeout_ms,
                            GCancellable *cancellable, GError **error)
{
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    g_autoptr(GSubprocess) child = NULL;
    g_autoptr(GSocket) socket = NULL;
    g_autoptr(GSocketConnection) stream = NULL;
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GMainLoop) loop = NULL;
    g_autofree gchar *uid_text = g_strdup_printf ("%u", uid), *timeout_text = g_strdup_printf ("%u", timeout_ms);
    gchar *environment[] = { "PATH=/usr/bin:/bin", "LC_ALL=C", NULL };
    struct stat runtime;
    struct ucred peer;
    socklen_t peer_size = sizeof (peer);
    int channels[2] = { -1, -1 }, executable = -1, duplicate = -1, descriptor = -1;
    Pecm30BusPacket packet = { 0 };
    BusOperation operation = { 0 };
    gint64 deadline = g_get_monotonic_time () + timeout_ms * G_TIME_SPAN_MILLISECOND;

    if (geteuid () || prctl (PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 ||
        timeout_ms < 100 || timeout_ms > 30000 || uid == G_MAXUINT32) {
        bus_invalid (error, "Invalid root speech bus transport request");
        return NULL;
    }
    if (g_cancellable_set_error_if_cancelled (cancellable, error))
        return NULL;
    if (fstat (runtime_descriptor, &runtime) < 0) {
        bus_errno (error, "Inspect pinned session runtime");
        return NULL;
    }
    if (!S_ISDIR (runtime.st_mode) || runtime.st_uid != uid || (runtime.st_mode & 07777) != 0700 ||
        !(fcntl (runtime_descriptor, F_GETFL) & O_PATH)) {
        bus_invalid (error, "Session runtime is not a validated O_PATH directory");
        return NULL;
    }
    executable = helper_open (helper, error);
    if (executable < 0)
        return NULL;
    duplicate = fcntl (runtime_descriptor, F_DUPFD_CLOEXEC, 6);
    if (duplicate < 0 || socketpair (AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channels) < 0) {
        bus_errno (error, "Prepare private speech bus handoff");
        goto finished;
    }
    launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_subprocess_launcher_set_environ (launcher, environment);
    g_subprocess_launcher_take_fd (launcher, executable, PECM30_BUS_EXEC_FD);
    executable = -1;
    g_subprocess_launcher_take_fd (launcher, duplicate, PECM30_BUS_RUNTIME_FD);
    duplicate = -1;
    g_subprocess_launcher_take_fd (launcher, channels[1], PECM30_BUS_CHANNEL_FD);
    channels[1] = -1;
    child = g_subprocess_launcher_spawn (launcher, error, "/proc/self/fd/5", "--connect", uid_text, timeout_text, NULL);
    g_clear_object (&launcher);
    if (!child)
        goto finished;
    if (!receive_packet (channels[0], deadline, cancellable, &packet, &descriptor, error)) {
        shutdown (channels[0], SHUT_RDWR);
        g_subprocess_wait (child, NULL, NULL);
        goto finished;
    }
    context = g_main_context_new ();
    loop = g_main_loop_new (context, FALSE);
    operation.loop = loop;
    operation.child = child;
    operation.channel = channels[0];
    g_main_context_push_thread_default (context);
    g_subprocess_wait_check_async (child, NULL, child_finished, &operation);
    gboolean child_ok = wait_operation (&operation, context, deadline, cancellable);
    g_main_context_pop_thread_default (context);
    operation.child = NULL;
    if (!child_ok) {
        g_propagate_error (error, g_steal_pointer (&operation.failure));
        goto finished;
    }
    if (packet.uid != uid || packet.gid != runtime.st_gid || !packet.peer_pid ||
        packet.runtime_device != (guint64) runtime.st_dev || packet.runtime_inode != (guint64) runtime.st_ino ||
        packet.guid[32] || strlen (packet.guid) != 32 || !g_dbus_is_guid (packet.guid)) {
        bus_invalid (error, "Authenticated speech bus receipt changed session identity");
        goto finished;
    }
    if (getsockopt (descriptor, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) < 0) {
        bus_errno (error, "Inspect authenticated bus peer");
        goto finished;
    }
    if (peer_size != sizeof (peer) || peer.uid != uid || peer.gid != runtime.st_gid || (guint32) peer.pid != packet.peer_pid) {
        bus_invalid (error, "Authenticated speech bus peer changed identity");
        goto finished;
    }
    socket = g_socket_new_from_fd (descriptor, error);
    if (!socket)
        goto finished;
    descriptor = -1;
    stream = g_socket_connection_factory_create_connection (socket);
    if (remaining_ms (deadline, cancellable, error) < 0)
        goto finished;
    close (channels[0]);
    return g_steal_pointer (&stream);

finished:
    if (socket)
        g_socket_close (socket, NULL);
    for (guint index = 0; index < G_N_ELEMENTS (channels); index++)
        if (channels[index] >= 0)
            close (channels[index]);
    if (executable >= 0)
        close (executable);
    if (duplicate >= 0)
        close (duplicate);
    if (descriptor >= 0)
        close (descriptor);
    return NULL;
}

GDBusConnection *
pecm30_speech_bus_connect_sync (int runtime_descriptor, guint32 uid, const gchar *helper, guint timeout_ms,
                               GCancellable *cancellable, GError **error)
{
    gint64 deadline = g_get_monotonic_time () + timeout_ms * G_TIME_SPAN_MILLISECOND;
    g_autoptr(GSocketConnection) stream = pecm30_speech_bus_open_sync (runtime_descriptor, uid, helper, timeout_ms, cancellable, error);
    g_autoptr(GMainContext) context = g_main_context_new ();
    g_autoptr(GMainLoop) loop = g_main_loop_new (context, FALSE);
    g_autoptr(GDBusConnection) bus = NULL;
    g_autoptr(GDBusConnection) pending_bus = NULL;
    g_autoptr(GVariant) reply = NULL;
    BusOperation operation = { .loop = loop };
    GSocket *socket;
    guint32 authenticated_uid;
    const gchar *identity;
    int timeout;

    if (!stream)
        return NULL;
    socket = g_socket_connection_get_socket (stream);
    operation.socket = socket;
    operation.completed = FALSE;
    pending_bus = g_object_new (G_TYPE_DBUS_CONNECTION, "stream", stream,
                                "flags", G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, "exit-on-close", FALSE, NULL);
    g_main_context_push_thread_default (context);
    g_async_initable_init_async (G_ASYNC_INITABLE (pending_bus), G_PRIORITY_DEFAULT, NULL, bus_connected, &operation);
    gboolean connected = wait_operation (&operation, context, deadline, cancellable);
    g_main_context_pop_thread_default (context);
    bus = g_steal_pointer (&operation.bus);
    if (bus)
        g_dbus_connection_set_exit_on_close (bus, FALSE);
    if (!connected) {
        g_propagate_error (error, g_steal_pointer (&operation.failure));
        goto finished;
    }
    timeout = remaining_ms (deadline, cancellable, error);
    if (timeout < 0)
        goto finished;
    reply = g_dbus_connection_call_sync (bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "GetConnectionUnixUser", g_variant_new ("(s)", g_dbus_connection_get_unique_name (bus)), G_VARIANT_TYPE ("(u)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout, cancellable, error);
    if (!reply)
        goto finished;
    g_variant_get (reply, "(u)", &authenticated_uid);
    if (authenticated_uid != uid) {
        bus_invalid (error, "Bus daemon did not authenticate the selected session UID");
        goto finished;
    }
    g_clear_pointer (&reply, g_variant_unref);
    timeout = remaining_ms (deadline, cancellable, error);
    if (timeout < 0)
        goto finished;
    reply = g_dbus_connection_call_sync (bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "GetId", NULL, G_VARIANT_TYPE ("(s)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout, cancellable, error);
    if (!reply)
        goto finished;
    g_variant_get (reply, "(&s)", &identity);
    if (!g_dbus_is_guid (identity)) {
        bus_invalid (error, "Message bus did not return a valid independent bus identity");
        goto finished;
    }
    if (remaining_ms (deadline, cancellable, error) < 0)
        goto finished;
    return g_steal_pointer (&bus);

finished:
    if (bus)
        g_dbus_connection_close_sync (bus, NULL, NULL);
    if (socket)
        g_socket_close (socket, NULL);
    return NULL;
}

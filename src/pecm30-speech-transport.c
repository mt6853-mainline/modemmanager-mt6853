#include "pecm30-speech-transport.h"
#include "pecm30-speech-usip-core.h"

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define SPEECH_DEVICE "/dev/ccci_aud"
#define SPEECH_DEVICE_NUMBER "/sys/class/misc/ccci_aud/dev"
#define SPEECH_PARAMETER_BYTES PECM30_SPEECH_USIP_BLOB_SIZE
#define SPEECH_RECEIVE_BUDGET 8U

typedef enum { TRANSPORT_NEW, TRANSPORT_OPEN, TRANSPORT_FAULTED, TRANSPORT_CLOSED, TRANSPORT_RELEASED } TransportMode;

struct _Pecm30SpeechTransport {
    GObject parent;
    GWeakRef owner;
    GMainContext *context;
    GThread *thread;
    Pecm30SpeechScope scope;
    Pecm30SpeechTransportValidate validate;
    TransportMode mode;
    int descriptor;
    struct stat identity;
    GSource *receiver;
    GSource *writable;
    GSource *deadline;
    GSource *cancellation;
    GTask *send;
    GBytes *packet;
    guint64 received;
    guint64 queued;
    gboolean attempted;
    gboolean uncertain;
    gboolean released;
    gboolean release_returned;
    gchar *failure;
};

G_DEFINE_TYPE (Pecm30SpeechTransport, pecm30_speech_transport, G_TYPE_OBJECT)

static guint transport_signals[2];

static gboolean
transport_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static void
source_clear (GSource **source)
{
    if (!*source)
        return;
    g_source_destroy (*source);
    g_source_unref (*source);
    *source = NULL;
}

static void
transport_send_complete (Pecm30SpeechTransport *self, const GError *error)
{
    GTask *task = g_steal_pointer (&self->send);

    source_clear (&self->writable);
    source_clear (&self->deadline);
    source_clear (&self->cancellation);
    g_clear_pointer (&self->packet, g_bytes_unref);
    if (!task)
        return;
    if (error)
        g_task_return_error (task, g_error_copy (error));
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
transport_fault (Pecm30SpeechTransport *self, const GError *error)
{
    g_autoptr(Pecm30SpeechTransport) keep_alive = g_object_ref (self);

    if (self->mode == TRANSPORT_FAULTED || self->mode == TRANSPORT_CLOSED)
        return;
    self->mode = TRANSPORT_FAULTED;
    self->uncertain |= self->attempted;
    self->failure = g_strdup (error->message);
    source_clear (&self->receiver);
    transport_send_complete (self, error);
    g_signal_emit (self, transport_signals[1], 0, error);
}

static gboolean
transport_errno (Pecm30SpeechTransport *self, GError **error, const gchar *operation, gboolean fault)
{
    int saved = errno;
    g_autoptr(GError) failure = g_error_new (G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", operation, g_strerror (saved));

    if (fault)
        transport_fault (self, failure);
    g_propagate_error (error, g_steal_pointer (&failure));
    return FALSE;
}

static gboolean
transport_validate (Pecm30SpeechTransport *self, gboolean idle, GError **error)
{
    g_autoptr(GObject) owner = NULL;
    g_autoptr(GError) failure = NULL;
    struct stat current;

    if (self->thread != g_thread_self ())
        return transport_error (error, G_IO_ERROR_FAILED, "Speech transport belongs to another thread/context");
    if (self->mode != TRANSPORT_OPEN)
        return transport_error (error, G_IO_ERROR_CLOSED, "Speech transport is not open or is faulted");
    if (idle && self->send)
        return transport_error (error, G_IO_ERROR_PENDING, "Speech transport has a pending kernel queue operation");
    owner = g_weak_ref_get (&self->owner);
    if (!owner || !self->validate (owner, &self->scope, &failure) || failure) {
        if (!failure)
            failure = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech physical provider is unavailable");
        transport_fault (self, failure);
        g_propagate_error (error, g_steal_pointer (&failure));
        return FALSE;
    }
    if (lstat (SPEECH_DEVICE, &current) < 0)
        return transport_errno (self, error, "Revalidate speech node", TRUE);
    if (!S_ISCHR (current.st_mode) || current.st_dev != self->identity.st_dev ||
        current.st_ino != self->identity.st_ino || current.st_rdev != self->identity.st_rdev ||
        current.st_uid != 0 || (current.st_mode & 0022)) {
        failure = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech node identity or permissions changed");
        transport_fault (self, failure);
        g_propagate_error (error, g_steal_pointer (&failure));
        return FALSE;
    }
    return TRUE;
}

static gboolean
claim_rejected_before_change (Pecm30SpeechTransport *self);

static gboolean
release_rejected_before_change (Pecm30SpeechTransport *self, guint64 call_id, guint64 transaction_id);

static gboolean
transport_ioctl (Pecm30SpeechTransport *self, unsigned long command, gpointer request, gboolean mutating, GError **error)
{
    guint64 release_call_id = 0, release_transaction_id = 0;

    if (!transport_validate (self, TRUE, error))
        return FALSE;
    if (command == PECM30_SPEECH_CALL_RELEASE) {
        const struct pecm30_speech_call_request *release = request;

        release_call_id = release->call_id;
        release_transaction_id = release->transaction_id;
    }
    self->attempted |= mutating;
    if (ioctl (self->descriptor, command, request) < 0) {
        int saved = errno;

        if (command == PECM30_SPEECH_CALL_CLAIM && saved == EBUSY && claim_rejected_before_change (self))
            return transport_error (error, G_IO_ERROR_BUSY, "Speech CLAIM was rejected; fresh kernel evidence still proves the same unclaimed owner");
        if (command == PECM30_SPEECH_CALL_RELEASE && saved == EBUSY &&
            release_rejected_before_change (self, release_call_id, release_transaction_id))
            return transport_error (error, G_IO_ERROR_BUSY, "Speech release was rejected; fresh kernel evidence proves the same idle managed owner, not hardware quiet");
        errno = saved;
        return transport_errno (self, error, "Speech ioctl", mutating || (errno != EBUSY && errno != EAGAIN));
    }
    if (command == PECM30_SPEECH_CALL_RELEASE)
        self->release_returned = TRUE;
    return transport_validate (self, TRUE, error);
}

gboolean
pecm30_speech_transport_release_returned (Pecm30SpeechTransport *self)
{
    return self->release_returned;
}

static gboolean
memory_scope_valid (Pecm30SpeechTransport *self, const struct pecm30_speech_shm_request *memory)
{
    return memory->version == PECM30_SPEECH_SHM_ABI && memory->epoch == self->scope.epoch &&
        memory->generation == self->scope.generation && !(memory->flags & ~31U) &&
        !memory->reserved[0] && !memory->reserved[1];
}

static gboolean
call_scope_valid (Pecm30SpeechTransport *self, const struct pecm30_speech_call_request *call)
{
    return call->version == PECM30_SPEECH_CALL_ABI && call->epoch == self->scope.epoch &&
        call->generation == self->scope.generation && !(call->flags & ~31U) &&
        call->phase <= PECM30_SPEECH_CALL_CANCEL_RESET_REQUIRED && !call->reserved[0] && !call->reserved[1];
}

static gboolean
claim_rejected_before_change (Pecm30SpeechTransport *self)
{
    struct pecm30_speech_call_request call = {.version = PECM30_SPEECH_CALL_ABI};

    return ioctl (self->descriptor, PECM30_SPEECH_CALL_INFO, &call) == 0 && call_scope_valid (self, &call) &&
        !call.flags && call.phase == PECM30_SPEECH_CALL_IDLE && !call.pending_id && !call.timeout_ms &&
        !call.call_id && !call.transaction_id && transport_validate (self, TRUE, NULL);
}

static gboolean
release_rejected_before_change (Pecm30SpeechTransport *self, guint64 call_id, guint64 transaction_id)
{
    struct pecm30_speech_call_request call = {.version = PECM30_SPEECH_CALL_ABI};

    return ioctl (self->descriptor, PECM30_SPEECH_CALL_INFO, &call) == 0 && call_scope_valid (self, &call) &&
        (call.flags & PECM30_SPEECH_CALL_MANAGED) &&
        !(call.flags & ~(PECM30_SPEECH_CALL_MANAGED | PECM30_SPEECH_CALL_STOP_REQUESTED | PECM30_SPEECH_CALL_ON_CANCELLED)) &&
        call.phase == PECM30_SPEECH_CALL_IDLE && !call.pending_id && call.call_id == call_id &&
        call.transaction_id == transaction_id && call.timeout_ms >= 100 && call.timeout_ms <= 30000 &&
        transport_validate (self, TRUE, NULL);
}

static gboolean
copy_cursor_valid (guint32 cursor)
{
    if (cursor >= PECM30_SPEECH_USIP_PARAM_SIZE)
        return FALSE;
    return PECM30_SPEECH_USIP_PARAM_SIZE - cursor < SPEECH_PARAMETER_BYTES ||
        cursor <= PECM30_SPEECH_USIP_PARAM_SIZE - 16U - SPEECH_PARAMETER_BYTES;
}

static gboolean
copied_indices_valid (guint32 cursor, guint32 index, guint32 next)
{
    guint32 position = PECM30_SPEECH_USIP_PARAM_SIZE - cursor < SPEECH_PARAMETER_BYTES ? 0 : cursor;

    return copy_cursor_valid (cursor) && index == position &&
        next == (index + SPEECH_PARAMETER_BYTES) % PECM30_SPEECH_USIP_PARAM_SIZE;
}

static gboolean
transport_receipt (Pecm30SpeechTransport *self, gboolean valid, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (valid)
        return TRUE;
    failure = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech kernel receipt has a different ABI/scope or invalid fields");
    transport_fault (self, failure);
    g_propagate_error (error, g_steal_pointer (&failure));
    return FALSE;
}

gboolean
pecm30_speech_transport_inspect (Pecm30SpeechTransport *self, Pecm30SpeechTransportInfo *info, GError **error)
{
    Pecm30SpeechTransportInfo observed = {.call.version = PECM30_SPEECH_CALL_ABI,
        .shared.version = PECM30_SPEECH_SHM_ABI, .usip.version = PECM30_SPEECH_SHM_ABI};
    struct pecm30_speech_call_request final_call = {.version = PECM30_SPEECH_CALL_ABI};

    if (!info)
        return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech inspection requires an output");
    if (!transport_ioctl (self, PECM30_SPEECH_CALL_INFO, &observed.call, FALSE, error) ||
        !transport_ioctl (self, PECM30_SPEECH_SHM_INFO, &observed.shared, FALSE, error) ||
        !transport_ioctl (self, PECM30_SPEECH_USIP_INFO, &observed.usip, FALSE, error) ||
        !transport_ioctl (self, PECM30_SPEECH_CALL_INFO, &final_call, FALSE, error))
        return FALSE;
    if (!transport_receipt (self, call_scope_valid (self, &observed.call) && call_scope_valid (self, &final_call) &&
        memory_scope_valid (self, &observed.shared) && memory_scope_valid (self, &observed.usip) &&
        !observed.shared.data && !observed.shared.length && !observed.shared.next_index &&
        !observed.usip.data && !observed.usip.length && !observed.usip.next_index, error))
        return FALSE;
    if (memcmp (&observed.call, &final_call, sizeof (final_call)) || observed.shared.flags != observed.usip.flags ||
        observed.shared.header_version != observed.usip.header_version || observed.shared.modem_version != observed.usip.modem_version)
        return transport_error (error, G_IO_ERROR_BUSY, "Speech kernel observations changed during inspection");
    *info = observed;
    return TRUE;
}

gboolean
pecm30_speech_transport_open (Pecm30SpeechTransport *self, GError **error)
{
    g_autoptr(Pecm30SpeechTransport) keep_alive = g_object_ref (self);
    g_autofree gchar *number = NULL;
    g_auto(GStrv) components = NULL;
    g_autoptr(GObject) owner = NULL;
    g_autoptr(GError) failure = NULL;
    guint64 major_number, minor_number;
    Pecm30SpeechTransportInfo info;

    if (self->thread != g_thread_self () || self->mode != TRANSPORT_NEW)
        return transport_error (error, G_IO_ERROR_BUSY, "Speech transport can only be explicitly opened once by its owner");
    owner = g_weak_ref_get (&self->owner);
    if (!owner || !self->validate (owner, &self->scope, &failure) || failure) {
        if (!failure)
            failure = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech physical provider is unavailable before open");
        g_propagate_error (error, g_steal_pointer (&failure));
        return FALSE;
    }
    if (!g_file_get_contents (SPEECH_DEVICE_NUMBER, &number, NULL, error))
        return FALSE;
    components = g_strsplit (g_strstrip (number), ":", -1);
    if (g_strv_length (components) != 2 ||
        !g_ascii_string_to_unsigned (components[0], 10, 0, G_MAXUINT, &major_number, NULL) ||
        !g_ascii_string_to_unsigned (components[1], 10, 0, G_MAXUINT, &minor_number, NULL) ||
        major (makedev (major_number, minor_number)) != major_number ||
        minor (makedev (major_number, minor_number)) != minor_number)
        return transport_error (error, G_IO_ERROR_INVALID_DATA, "Invalid speech misc-device number");
    self->descriptor = open (SPEECH_DEVICE, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (self->descriptor < 0)
        return transport_errno (self, error, "Open privileged speech port", FALSE);
    if (fstat (self->descriptor, &self->identity) < 0) {
        transport_errno (self, error, "Inspect opened speech port", FALSE);
        goto failed;
    }
    if (!S_ISCHR (self->identity.st_mode) || self->identity.st_rdev != makedev (major_number, minor_number)) {
        transport_error (error, G_IO_ERROR_INVALID_DATA, "Speech descriptor is not the expected misc character device");
        goto failed;
    }
    self->mode = TRANSPORT_OPEN;
    if (!pecm30_speech_transport_inspect (self, &info, error))
        goto failed;
    return TRUE;
failed:
    pecm30_speech_transport_close (self);
    return FALSE;
}

static gboolean
transport_receive (int descriptor, GIOCondition condition, gpointer data)
{
    g_autoptr(Pecm30SpeechTransport) self = g_object_ref (data);
    g_autoptr(GError) error = NULL;

    if (condition & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech receive descriptor lost its physical provider");
        transport_fault (self, error);
        return G_SOURCE_REMOVE;
    }
    for (guint packet_count = 0; packet_count < SPEECH_RECEIVE_BUDGET; packet_count++) {
        guint8 buffer[PECM30_SPEECH_PACKET_MAX];
        struct pecm30_speech_message message;
        ssize_t length;
        g_autoptr(GBytes) bytes = NULL;

        if (!transport_validate (self, FALSE, &error))
            return G_SOURCE_REMOVE;
        length = read (descriptor, buffer, sizeof (buffer));
        if (length < 0 && (errno == EAGAIN || errno == EINTR))
            return G_SOURCE_CONTINUE;
        if (length < 0) {
            transport_errno (self, &error, "Read speech record", TRUE);
            return G_SOURCE_REMOVE;
        }
        if (!transport_validate (self, FALSE, &error))
            return G_SOURCE_REMOVE;
        if (!length || pecm30_speech_decode_md (buffer, (size_t) length, &message)) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech receive record is empty, truncated or malformed");
            transport_fault (self, error);
            return G_SOURCE_REMOVE;
        }
        self->received++;
        bytes = g_bytes_new (buffer, (gsize) length);
        g_signal_emit (self, transport_signals[0], 0, bytes);
        if (self->mode != TRANSPORT_OPEN || !self->receiver)
            return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

gboolean
pecm30_speech_transport_start_receiver (Pecm30SpeechTransport *self, GError **error)
{
    if (!transport_validate (self, FALSE, error))
        return FALSE;
    if (!self->receiver) {
        self->receiver = g_unix_fd_source_new (self->descriptor, G_IO_IN | G_IO_ERR | G_IO_HUP | G_IO_NVAL);
        g_source_set_callback (self->receiver, G_SOURCE_FUNC (transport_receive), self, NULL);
        g_source_attach (self->receiver, self->context);
    }
    return TRUE;
}

static gboolean
transport_try_send (int descriptor, GIOCondition condition, gpointer data)
{
    Pecm30SpeechTransport *self = data;
    g_autoptr(GError) error = NULL;
    GCancellable *cancellable = g_task_get_cancellable (self->send);
    gsize length;
    const guint8 *bytes;
    ssize_t written;

    if (cancellable && g_cancellable_is_cancelled (cancellable)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Speech enqueue cancelled before acceptance; no quiet proof");
        transport_send_complete (self, error);
        return G_SOURCE_REMOVE;
    }
    if (condition & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech send descriptor is no longer available");
        transport_fault (self, error);
        return G_SOURCE_REMOVE;
    }
    if (!transport_validate (self, FALSE, &error))
        return G_SOURCE_REMOVE;
    bytes = g_bytes_get_data (self->packet, &length);
    written = write (descriptor, bytes, length);
    if (written < 0 && (errno == EAGAIN || errno == EINTR))
        return G_SOURCE_CONTINUE;
    self->attempted = TRUE;
    if (written < 0) {
        transport_errno (self, &error, "Enqueue speech record", TRUE);
        return G_SOURCE_REMOVE;
    }
    if (written != (ssize_t) length) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT, "Speech record acceptance is partial or uncertain; never replay");
        transport_fault (self, error);
        return G_SOURCE_REMOVE;
    }
    self->queued++;
    if (!transport_validate (self, FALSE, &error))
        return G_SOURCE_REMOVE;
    transport_send_complete (self, NULL);
    return G_SOURCE_REMOVE;
}

static gboolean
transport_send_deadline (Pecm30SpeechTransport *self)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
        "Speech kernel enqueue deadline expired before acceptance; no automatic replay");

    transport_send_complete (self, error);
    return G_SOURCE_REMOVE;
}

static gboolean
transport_send_cancelled (GCancellable *cancellable, Pecm30SpeechTransport *self)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
        "Speech kernel enqueue cancelled before acceptance; hardware quiet is not established");

    transport_send_complete (self, error);
    return G_SOURCE_REMOVE;
}

void
pecm30_speech_transport_send (Pecm30SpeechTransport *self, const struct pecm30_speech_message *message,
                             GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task;
    gboolean owner_thread = self->thread == g_thread_self ();
    g_autoptr(GError) error = NULL;
    guint8 encoded[PECM30_SPEECH_PACKET_MAX];
    size_t length;
    int result;

    if (owner_thread)
        g_main_context_push_thread_default (self->context);
    task = g_task_new (self, cancellable, callback, user_data);
    if (owner_thread)
        g_main_context_pop_thread_default (self->context);
    g_task_set_check_cancellable (task, FALSE);
    if (!transport_validate (self, TRUE, &error))
        goto failed;
    result = pecm30_speech_encode_ap_user (message, encoded, sizeof (encoded), &length);
    if (result) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid AP speech record");
        goto failed;
    }
    self->send = task;
    self->packet = g_bytes_new (encoded, length);
    self->deadline = g_timeout_source_new (self->scope.timeout_ms);
    g_source_set_callback (self->deadline, (GSourceFunc) transport_send_deadline, self, NULL);
    g_source_attach (self->deadline, self->context);
    if (cancellable) {
        self->cancellation = g_cancellable_source_new (cancellable);
        g_source_set_callback (self->cancellation, G_SOURCE_FUNC (transport_send_cancelled), self, NULL);
        g_source_attach (self->cancellation, self->context);
    }
    self->writable = g_unix_fd_source_new (self->descriptor, G_IO_OUT | G_IO_ERR | G_IO_HUP | G_IO_NVAL);
    g_source_set_callback (self->writable, G_SOURCE_FUNC (transport_try_send), self, NULL);
    g_source_attach (self->writable, self->context);
    return;
failed:
    g_task_return_error (task, g_steal_pointer (&error));
    g_object_unref (task);
}

gboolean
pecm30_speech_transport_send_finish (Pecm30SpeechTransport *self, GAsyncResult *result, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

static gboolean
transport_memory (Pecm30SpeechTransport *self, unsigned long command, GBytes *parameters, guint32 index,
                   struct pecm30_speech_shm_request *receipt, GError **error)
{
    struct pecm30_speech_shm_request request = {.version = PECM30_SPEECH_SHM_ABI,
        .epoch = self->scope.epoch, .generation = self->scope.generation, .header_version = 0xaa55, .modem_version = 0x3000};
    gsize length = 0;

    if (!receipt)
        return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech memory operation requires a receipt");
    if (parameters) {
        request.data = (uintptr_t) g_bytes_get_data (parameters, &length);
        if (length != SPEECH_PARAMETER_BYTES || !copy_cursor_valid (index))
            return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech parameters require a full 48 KiB blob and explicit USIP cursor");
        request.length = (guint32) length;
        request.write_index = index;
    }
    if (!transport_ioctl (self, command, &request, TRUE, error) ||
        !transport_receipt (self, memory_scope_valid (self, &request) &&
        request.header_version == 0xaa55 && request.modem_version == 0x3000 &&
        (command == PECM30_SPEECH_USIP_PARAMS || (request.flags == (command == PECM30_SPEECH_USIP_INIT ? 19U : 3U) &&
         !request.data && !request.length && !request.write_index && !request.next_index)) &&
        (command != PECM30_SPEECH_USIP_PARAMS || (request.length == length &&
         request.data == (uintptr_t) g_bytes_get_data (parameters, NULL) &&
         request.flags == 23 && copied_indices_valid (index, request.write_index, request.next_index))), error))
        return FALSE;
    *receipt = request;
    return TRUE;
}

gboolean
pecm30_speech_transport_initialize (Pecm30SpeechTransport *self, gboolean usip,
                                   struct pecm30_speech_shm_request *receipt, GError **error)
{
    return transport_memory (self, usip ? PECM30_SPEECH_USIP_INIT : PECM30_SPEECH_SHM_INIT, NULL, 0, receipt, error);
}

gboolean
pecm30_speech_transport_copy_parameters (Pecm30SpeechTransport *self, GBytes *parameters, guint32 expected_index,
                                        struct pecm30_speech_shm_request *receipt, GError **error)
{
    if (!parameters)
        return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech parameter blob is required");
    return transport_memory (self, PECM30_SPEECH_USIP_PARAMS, parameters, expected_index, receipt, error);
}

gboolean
pecm30_speech_transport_stage (Pecm30SpeechTransport *self, GBytes *parameters, guint64 call_id,
                              guint64 transaction_id, guint32 expected_index, guint32 output_device,
                              struct pecm30_speech_stage_request *receipt, GError **error)
{
    struct pecm30_speech_stage_request request = {.version = PECM30_SPEECH_STAGE_ABI,
        .epoch = self->scope.epoch, .generation = self->scope.generation, .call_id = call_id, .transaction_id = transaction_id,
        .write_index = expected_index, .header_version = 0xaa55, .modem_version = 0x3000};
    gsize length;
    const guint8 *blob;

    if (!parameters || !receipt || !call_id || !transaction_id || !copy_cursor_valid (expected_index) ||
        (output_device != 1 && output_device != 2 && output_device != 4 && output_device != 8))
        return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech staging requires a current call, cursor and physical profile");
    blob = g_bytes_get_data (parameters, &length);
    request.data = (uintptr_t) blob;
    if (length != SPEECH_PARAMETER_BYTES)
        return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech staging requires exactly 48 KiB");
    if (((guint32) blob[3084] | ((guint32) blob[3085] << 8)) != output_device)
        return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech staged blob does not match the requested physical profile");
    request.length = (guint32) length;
    if (!transport_ioctl (self, PECM30_SPEECH_USIP_STAGE, &request, TRUE, error) ||
        !transport_receipt (self, request.version == PECM30_SPEECH_STAGE_ABI && !request.reserved &&
        request.epoch == self->scope.epoch && request.generation == self->scope.generation &&
        request.call_id == call_id && request.transaction_id == transaction_id && request.output_device == output_device &&
        request.length == length && request.data == (uintptr_t) g_bytes_get_data (parameters, NULL) &&
        request.header_version == 0xaa55 && request.modem_version == 0x3000 && request.flags == 31 &&
        copied_indices_valid (expected_index, request.write_index, request.next_index), error))
        return FALSE;
    *receipt = request;
    return TRUE;
}

static gboolean
transport_call (Pecm30SpeechTransport *self, unsigned long command, guint timeout_ms, guint64 call_id,
                 guint64 transaction_id, struct pecm30_speech_call_request *receipt, GError **error)
{
    struct pecm30_speech_call_request request = {.version = PECM30_SPEECH_CALL_ABI,
        .epoch = self->scope.epoch, .generation = self->scope.generation, .timeout_ms = timeout_ms,
        .call_id = call_id, .transaction_id = transaction_id};

    if (!receipt || (command == PECM30_SPEECH_CALL_CLAIM && (timeout_ms < 100 || timeout_ms > 30000)))
        return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech call operation requires a receipt and explicit valid ACK timeout");
    if (!transport_ioctl (self, command, &request, TRUE, error) ||
        !transport_receipt (self, call_scope_valid (self, &request) && (request.flags & PECM30_SPEECH_CALL_MANAGED) &&
        (command == PECM30_SPEECH_CALL_CLAIM || (request.call_id == call_id && request.transaction_id == transaction_id)) &&
        !request.reserved[0] && !request.reserved[1], error))
        return FALSE;
    *receipt = request;
    return TRUE;
}

gboolean
pecm30_speech_transport_claim (Pecm30SpeechTransport *self, guint timeout_ms,
                              struct pecm30_speech_call_request *receipt, GError **error)
{
    return transport_call (self, PECM30_SPEECH_CALL_CLAIM, timeout_ms, 0, 0, receipt, error);
}

gboolean
pecm30_speech_transport_cancel (Pecm30SpeechTransport *self, guint64 call_id, guint64 transaction_id,
                               struct pecm30_speech_call_request *receipt, GError **error)
{
    return transport_call (self, PECM30_SPEECH_CALL_CANCEL, 0, call_id, transaction_id, receipt, error);
}

gboolean
pecm30_speech_transport_reset (Pecm30SpeechTransport *self, guint64 call_id, guint64 transaction_id,
                              struct pecm30_speech_call_request *receipt, GError **error)
{
    return transport_call (self, PECM30_SPEECH_CALL_RESET, 0, call_id, transaction_id, receipt, error);
}

gboolean
pecm30_speech_transport_release (Pecm30SpeechTransport *self, guint64 call_id, guint64 transaction_id,
                                struct pecm30_speech_call_request *receipt, GError **error)
{
    struct pecm30_speech_call_request request = {.version = PECM30_SPEECH_CALL_ABI,
        .epoch = self->scope.epoch, .generation = self->scope.generation,
        .call_id = call_id, .transaction_id = transaction_id};

    if (!receipt)
        return transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech release requires a kernel receipt");
    if (!transport_ioctl (self, PECM30_SPEECH_CALL_RELEASE, &request, TRUE, error) ||
        !transport_receipt (self, request.version == PECM30_SPEECH_CALL_ABI &&
        request.epoch == self->scope.epoch && request.generation == self->scope.generation &&
        (request.flags & (PECM30_SPEECH_CALL_MANAGED | PECM30_SPEECH_CALL_RELEASED)) ==
            (PECM30_SPEECH_CALL_MANAGED | PECM30_SPEECH_CALL_RELEASED) &&
        !(request.flags & ~(PECM30_SPEECH_CALL_MANAGED | PECM30_SPEECH_CALL_RELEASED |
            PECM30_SPEECH_CALL_STOP_REQUESTED | PECM30_SPEECH_CALL_ON_CANCELLED)) &&
        request.phase == PECM30_SPEECH_CALL_IDLE && !request.pending_id &&
        request.call_id == call_id && request.transaction_id == transaction_id &&
        request.timeout_ms >= 100 && request.timeout_ms <= 30000 &&
        !request.reserved[0] && !request.reserved[1], error))
        return FALSE;
    source_clear (&self->receiver);
    self->released = TRUE;
    self->mode = TRANSPORT_RELEASED;
    *receipt = request;
    return TRUE;
}

GVariant *
pecm30_speech_transport_snapshot (Pecm30SpeechTransport *self)
{
    static const gchar *modes[] = {"new", "open", "faulted", "closed", "released"};
    GVariantBuilder status;

    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "phase", g_variant_new_string (modes[self->mode]));
    g_variant_builder_add (&status, "{sv}", "receiving", g_variant_new_boolean (self->receiver != NULL));
    g_variant_builder_add (&status, "{sv}", "enqueue-pending", g_variant_new_boolean (self->send != NULL));
    g_variant_builder_add (&status, "{sv}", "attempted", g_variant_new_boolean (self->attempted));
    g_variant_builder_add (&status, "{sv}", "uncertain", g_variant_new_boolean (self->uncertain));
    g_variant_builder_add (&status, "{sv}", "received", g_variant_new_uint64 (self->received));
    g_variant_builder_add (&status, "{sv}", "kernel-queued", g_variant_new_uint64 (self->queued));
    g_variant_builder_add (&status, "{sv}", "modem-acceptance-proved", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "normal-release-supported", g_variant_new_boolean (TRUE));
    g_variant_builder_add (&status, "{sv}", "normal-release-receipt", g_variant_new_boolean (self->released));
    g_variant_builder_add (&status, "{sv}", "same-generation-reopen-supported", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "audio-hardware-quiet-proved", g_variant_new_boolean (FALSE));
    if (self->failure)
        g_variant_builder_add (&status, "{sv}", "failure", g_variant_new_string (self->failure));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

gboolean
pecm30_speech_transport_has_scope (Pecm30SpeechTransport *self, const Pecm30SpeechScope *scope)
{
    return scope && !g_strcmp0 (scope->binding, self->scope.binding) && scope->epoch == self->scope.epoch &&
        scope->generation == self->scope.generation && scope->timeout_ms == self->scope.timeout_ms;
}

GMainContext *
pecm30_speech_transport_ref_owner_context (Pecm30SpeechTransport *self)
{
    return self->thread == g_thread_self () ? g_main_context_ref (self->context) : NULL;
}

void
pecm30_speech_transport_close (Pecm30SpeechTransport *self)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech transport closed; no hardware quiet or release proof");

    source_clear (&self->receiver);
    transport_send_complete (self, error);
    if (self->descriptor >= 0) {
        int descriptor = self->descriptor;

        self->descriptor = -1;
        if (close (descriptor) < 0)
            self->uncertain = TRUE;
    }
    self->uncertain |= self->attempted && !self->released;
    self->mode = TRANSPORT_CLOSED;
}

static void
pecm30_speech_transport_dispose (GObject *object)
{
    pecm30_speech_transport_close (PECM30_SPEECH_TRANSPORT (object));
    G_OBJECT_CLASS (pecm30_speech_transport_parent_class)->dispose (object);
}

static void
pecm30_speech_transport_finalize (GObject *object)
{
    Pecm30SpeechTransport *self = PECM30_SPEECH_TRANSPORT (object);

    g_weak_ref_clear (&self->owner);
    g_main_context_unref (self->context);
    g_thread_unref (self->thread);
    g_free ((gchar *) self->scope.binding);
    g_free (self->failure);
    G_OBJECT_CLASS (pecm30_speech_transport_parent_class)->finalize (object);
}

static void
pecm30_speech_transport_class_init (Pecm30SpeechTransportClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);

    object_class->dispose = pecm30_speech_transport_dispose;
    object_class->finalize = pecm30_speech_transport_finalize;
    transport_signals[0] = g_signal_new ("packet", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                                        NULL, G_TYPE_NONE, 1, G_TYPE_BYTES);
    transport_signals[1] = g_signal_new ("fault", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                                        NULL, G_TYPE_NONE, 1, G_TYPE_ERROR);
}

static void
pecm30_speech_transport_init (Pecm30SpeechTransport *self)
{
    self->descriptor = -1;
    self->context = g_main_context_ref_thread_default ();
    self->thread = g_thread_ref (g_thread_self ());
    g_weak_ref_init (&self->owner, NULL);
}

Pecm30SpeechTransport *
pecm30_speech_transport_new (GObject *owner, const Pecm30SpeechScope *scope,
                             Pecm30SpeechTransportValidate validate, GError **error)
{
    Pecm30SpeechTransport *self;

    if (!G_IS_OBJECT (owner) || !scope || !scope->binding || !scope->binding[0] || !scope->epoch ||
        !scope->generation || scope->timeout_ms < 100 || scope->timeout_ms > 120000 || !validate) {
        transport_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech transport requires a complete explicit physical scope and deadline");
        return NULL;
    }
    self = g_object_new (PECM30_TYPE_SPEECH_TRANSPORT, NULL);
    self->scope = *scope;
    self->scope.binding = g_strdup (scope->binding);
    self->validate = validate;
    g_weak_ref_set (&self->owner, owner);
    return self;
}

#define _GNU_SOURCE
#include "pecm30-speech-backend.h"
#include "pecm30-speech-media-guard.h"
#include "pecm30-speech-media-latch.h"
#include "pecm30-speech-media-protocol.h"
#include "pecm30-speech-pcm.h"
#include "pecm30-speech-reservation.h"
#include "pecm30-speech-route.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define BACKEND_JOURNAL_MAX 65536U
#define BACKEND_INTENT "intent"
#define BACKEND_NEXT "intent.next"
#define BACKEND_LOCK "owner.lock"

typedef enum { BACKEND_NEW, BACKEND_STARTING, BACKEND_ACTIVE, BACKEND_STOPPING,
               BACKEND_IDLE, BACKEND_FAULTED, BACKEND_RETIRED, BACKEND_CLAIMING } BackendMode;
typedef enum { STEP_NONE, STEP_SESSION, STEP_CHANNEL, STEP_RESERVE, STEP_START_CHECK, STEP_GUARD,
               STEP_SEND_ON, STEP_WAIT_ON, STEP_ACTIVE_CHECK, STEP_ACTIVE, STEP_STOP_CHECK,
               STEP_SEND_OFF, STEP_WAIT_OFF, STEP_RESET, STEP_CLEANUP, STEP_RELEASE, STEP_IDLE_CLAIM } BackendStep;

struct _Pecm30SpeechBackend {
    GObject parent;
    GWeakRef owner;
    GThread *thread;
    GMainContext *context;
    Pecm30SpeechBackendConfig config;
    Pecm30SpeechTransportValidate validate;
    Pecm30SpeechBackendFault fault_handler;
    gpointer fault_data;
    BackendMode mode;
    BackendStep step;
    GTask *start_task;
    GPtrArray *stop_tasks;
    GSource *tick;
    GSource *deadline;
    gint64 expires;
    guint64 operation;
    gboolean pending, want_stop, cancelling, disposed, channel_ready;
    gboolean reservation_held, guard_held, pcm_prepared, route_prepared, retire_requested;
    gboolean on_observed, off_observed;
    guint16 on_param16, off_param16;
    guint32 on_param32, off_param32;
    guint64 expected_call, expected_transaction;
    int card;
    guint32 parameter_cursor;
    Pecm30SpeechSession *session;
    Pecm30SpeechReservation *reservation;
    Pecm30SpeechMediaGuard *guard;
    Pecm30SpeechMediaLatch *media_latch;
    Pecm30SpeechPcm *pcm;
    Pecm30SpeechRoute *route;
    Pecm30SpeechTransport *transport;
    Pecm30SpeechPrepare *prepare;
    GBytes *speech_info;
    Pecm30SpeechParameterIdentity parameter_identity;
    Pecm30SpeechTransportInfo kernel;
    Pecm30SpeechProof active_proof;
    Pecm30SpeechProof last_stop;
    GVariant *route_snapshot;
    int journal, journal_lock, ownership_receipt;
    struct stat directory_identity, record_identity, lock_identity;
    gchar *record, *nonce, *failure;
    guint64 record_sequence;
    gboolean journal_owned, journal_touched;
};

typedef struct {
    Pecm30SpeechBackend *self;
    guint64 operation;
    BackendStep step;
} BackendCall;

G_DEFINE_TYPE (Pecm30SpeechBackend, pecm30_speech_backend, G_TYPE_OBJECT)

static guint idle_claimed_signal;

static void backend_drive (Pecm30SpeechBackend *self);
static void backend_fault (Pecm30SpeechBackend *self, const GError *error);
static void backend_schedule (Pecm30SpeechBackend *self, guint milliseconds);
static void native_request_stop (gpointer data);
static gboolean kernel_inspect (Pecm30SpeechBackend *self, GError **error);

static gboolean
backend_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static gboolean
backend_errno (GError **error, const gchar *operation)
{
    int saved = errno;

    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", operation, g_strerror (saved));
    return FALSE;
}

static gboolean
backend_physical (Pecm30SpeechBackend *self, const Pecm30SpeechScope *scope, GError **error)
{
    g_autoptr(GObject) owner = NULL;

    if (self->thread != g_thread_self () || !scope || g_strcmp0 (scope->binding, self->config.scope.binding) ||
        scope->epoch != self->config.scope.epoch || scope->generation != self->config.scope.generation ||
        scope->timeout_ms != self->config.scope.timeout_ms)
        return backend_error (error, G_IO_ERROR_FAILED, "Native speech backend has a foreign thread or physical scope");
    owner = g_weak_ref_get (&self->owner);
    if (!owner || !self->validate (owner, scope, error) || (error && *error)) {
        if (error && !*error)
            backend_error (error, G_IO_ERROR_CLOSED, "Native speech physical provider is unavailable");
        return FALSE;
    }
    return TRUE;
}

static gboolean
journal_metadata (const struct stat *metadata, gboolean directory)
{
    return metadata->st_uid == 0 && (metadata->st_mode & 07777) == (directory ? 0700 : 0600) &&
        (directory ? S_ISDIR (metadata->st_mode) && metadata->st_nlink >= 1 :
         S_ISREG (metadata->st_mode) && metadata->st_nlink == 1);
}

static gboolean
journal_same (const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino &&
        first->st_uid == second->st_uid && first->st_mode == second->st_mode && first->st_nlink == second->st_nlink;
}

static gboolean
journal_absent (Pecm30SpeechBackend *self, const gchar *name, GError **error)
{
    struct stat metadata;

    if (fstatat (self->journal, name, &metadata, AT_SYMLINK_NOFOLLOW) == 0)
        return backend_error (error, G_IO_ERROR_EXISTS, "Native speech refuses an existing intent or interrupted journal update");
    return errno == ENOENT || backend_errno (error, "Inspect speech intent absence");
}

static gboolean
journal_read (Pecm30SpeechBackend *self, const gchar *name, const gchar *expected,
              const struct stat *identity, struct stat *observed, GError **error)
{
    int descriptor;
    struct stat metadata;
    gchar *bytes = NULL;
    gsize size, offset = 0;
    gboolean success = FALSE;

    if (!expected || !expected[0] || strlen (expected) > BACKEND_JOURNAL_MAX)
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech journal has no bounded owned record to compare");
    size = strlen (expected);
    descriptor = openat (self->journal, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0)
        return backend_errno (error, "Open owned speech journal");
    if (fstat (descriptor, &metadata) < 0)
        backend_errno (error, "Inspect owned speech journal");
    else if (!journal_metadata (&metadata, FALSE) || metadata.st_size != (off_t) size ||
             (identity && !journal_same (identity, &metadata)))
        backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech journal identity, owner or size changed");
    else {
        bytes = g_malloc (size + 1);
        while (offset < size) {
            ssize_t count = read (descriptor, bytes + offset, size - offset);

            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                break;
            offset += count;
        }
        if (offset != size || memcmp (bytes, expected, size))
            backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech journal bytes changed or could not be read completely");
        else {
            if (observed)
                *observed = metadata;
            success = TRUE;
        }
    }
    if (close (descriptor) < 0 && success)
        success = backend_errno (error, "Close speech journal readback");
    g_free (bytes);
    return success;
}

static gboolean
journal_validate (Pecm30SpeechBackend *self, GError **error)
{
    struct stat directory, descriptor, path;

    if (fstat (self->journal, &directory) < 0 || fstat (self->journal_lock, &descriptor) < 0 ||
        fstatat (self->journal, BACKEND_LOCK, &path, AT_SYMLINK_NOFOLLOW) < 0)
        return backend_errno (error, "Revalidate native speech journal ownership");
    if (!journal_metadata (&directory, TRUE) || !journal_same (&directory, &self->directory_identity) ||
        !journal_metadata (&descriptor, FALSE) || descriptor.st_size || !journal_same (&descriptor, &path) ||
        !journal_same (&descriptor, &self->lock_identity))
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech journal directory or ownership lock changed");
    return journal_absent (self, BACKEND_NEXT, error) && (!self->journal_owned ||
        journal_read (self, BACKEND_INTENT, self->record, &self->record_identity, NULL, error));
}

static void
journal_revoke (Pecm30SpeechBackend *self)
{
    if (self->ownership_receipt >= 0) {
        close (self->ownership_receipt);
        self->ownership_receipt = -1;
    }
}

static gboolean
journal_attest (Pecm30SpeechBackend *self, const gchar *phase, GError **error)
{
    const int seals = F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
    const struct stat *record = &self->record_identity;
    struct stat directory;
    g_autofree gchar *digest = NULL, *receipt = NULL;
    int descriptor, confirmed;

    if (self->retire_requested || self->record_sequence < 2)
        return TRUE;
    if (self->disposed || self->mode == BACKEND_FAULTED || !journal_validate (self, error))
        return FALSE;
    if (fstat (self->journal, &directory) < 0)
        return backend_errno (error, "Inspect committed speech directory");
    digest = g_compute_checksum_for_string (G_CHECKSUM_SHA256, self->record, -1);
    receipt = g_strdup_printf ("speech-v1 %s %" G_GUINT64_FORMAT " %s %lu %lu %ld %ld %lu %lu %ld %ld %s\n",
        self->nonce, self->record_sequence, phase, (unsigned long) directory.st_dev, (unsigned long) directory.st_ino,
        (long) directory.st_ctim.tv_sec, (long) directory.st_ctim.tv_nsec,
        (unsigned long) record->st_dev, (unsigned long) record->st_ino,
        (long) record->st_ctim.tv_sec, (long) record->st_ctim.tv_nsec, digest);
    descriptor = memfd_create ("pecm30-speech-v1", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (descriptor < 0)
        return backend_errno (error, "Create speech ownership receipt");
    if (fchmod (descriptor, 0400) || write (descriptor, receipt, strlen (receipt)) != (ssize_t) strlen (receipt) ||
        fcntl (descriptor, F_ADD_SEALS, seals) || (confirmed = fcntl (descriptor, F_GET_SEALS)) < 0 ||
        (confirmed & seals) != seals) {
        close (descriptor);
        return backend_error (error, G_IO_ERROR_FAILED, "Cannot seal speech ownership receipt");
    }
    journal_revoke (self);
    self->ownership_receipt = descriptor;
    return TRUE;
}

static gboolean
journal_publish (Pecm30SpeechBackend *self, const gchar *phase, GError **error)
{
    GVariantBuilder record;
    g_autoptr(GVariant) value = NULL;
    g_autofree gchar *bytes = NULL;
    int descriptor, saved;
    gsize offset = 0, length;
    struct stat identity;

    if (!backend_physical (self, &self->config.scope, error) || !journal_validate (self, error))
        return FALSE;
    if (self->record_sequence == G_MAXUINT64)
        return backend_error (error, G_IO_ERROR_NO_SPACE, "Speech journal sequence is exhausted");
    g_variant_builder_init (&record, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&record, "{sv}", "schema", g_variant_new_string ("pecm30-native-speech-owner-v1"));
    g_variant_builder_add (&record, "{sv}", "binding", g_variant_new_string (self->config.scope.binding));
    g_variant_builder_add (&record, "{sv}", "epoch", g_variant_new_uint32 (self->config.scope.epoch));
    g_variant_builder_add (&record, "{sv}", "generation", g_variant_new_uint32 (self->config.scope.generation));
    g_variant_builder_add (&record, "{sv}", "owner", g_variant_new_string (self->nonce));
    g_variant_builder_add (&record, "{sv}", "sequence", g_variant_new_uint64 (self->record_sequence + 1));
    g_variant_builder_add (&record, "{sv}", "phase", g_variant_new_string (phase));
    g_variant_builder_add (&record, "{sv}", "call-id", g_variant_new_uint64 (self->kernel.call.call_id));
    g_variant_builder_add (&record, "{sv}", "transaction-id", g_variant_new_uint64 (self->kernel.call.transaction_id));
    g_variant_builder_add (&record, "{sv}", "kernel-phase", g_variant_new_uint32 (self->kernel.call.phase));
    g_variant_builder_add (&record, "{sv}", "kernel-flags", g_variant_new_uint32 (self->kernel.call.flags));
    g_variant_builder_add (&record, "{sv}", "last-ack-id", g_variant_new_uint32 (self->kernel.call.last_ack_id));
    g_variant_builder_add (&record, "{sv}", "expected-call-id", g_variant_new_uint64 (self->expected_call));
    g_variant_builder_add (&record, "{sv}", "expected-transaction-id", g_variant_new_uint64 (self->expected_transaction));
    if (self->route_snapshot)
        g_variant_builder_add (&record, "{sv}", "route-before-write", self->route_snapshot);
    value = g_variant_ref_sink (g_variant_builder_end (&record));
    bytes = g_variant_print (value, TRUE);
    length = strlen (bytes);
    if (!length || length > BACKEND_JOURNAL_MAX)
        return backend_error (error, G_IO_ERROR_NO_SPACE, "Speech journal record exceeds its fixed bound");
    descriptor = openat (self->journal, BACKEND_NEXT, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (descriptor < 0)
        return backend_errno (error, "Create exclusive native speech journal transaction");
    self->journal_touched = TRUE;
    while (offset < length) {
        ssize_t count = write (descriptor, bytes + offset, length - offset);

        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        offset += count;
    }
    saved = offset == length ? fsync (descriptor) : -1;
    if (close (descriptor) < 0)
        saved = -1;
    if (saved < 0)
        return backend_error (error, G_IO_ERROR_FAILED, "Speech journal write/flush/close failed; pending evidence is retained");
    if (self->journal_owned) {
        if (!journal_read (self, BACKEND_INTENT, self->record, &self->record_identity, NULL, error))
            return FALSE;
        if (syscall (SYS_renameat2, self->journal, BACKEND_NEXT, self->journal, BACKEND_INTENT, RENAME_EXCHANGE) < 0)
            return backend_errno (error, "Exchange owned native speech journal transaction");
        if (!journal_read (self, BACKEND_NEXT, self->record, &self->record_identity, NULL, error))
            return FALSE;
    } else if (linkat (self->journal, BACKEND_NEXT, self->journal, BACKEND_INTENT, 0) < 0)
        return backend_errno (error, "Publish exclusive native speech ownership intent");
    if (unlinkat (self->journal, BACKEND_NEXT, 0) < 0 || fsync (self->journal) < 0)
        return backend_errno (error, "Flush native speech ownership transaction");
    if (!journal_read (self, BACKEND_INTENT, bytes, NULL, &identity, error))
        return FALSE;
    g_free (self->record);
    self->record = g_steal_pointer (&bytes);
    self->record_identity = identity;
    self->record_sequence++;
    self->journal_owned = TRUE;
    return backend_physical (self, &self->config.scope, error) && journal_attest (self, phase, error);
}

static gboolean
journal_claim (Pecm30SpeechBackend *self, GError **error)
{
    struct stat existing;
    gboolean created = FALSE;

    if (geteuid () != 0 || fstat (self->journal, &self->directory_identity) < 0 ||
        !journal_metadata (&self->directory_identity, TRUE))
        return backend_error (error, G_IO_ERROR_PERMISSION_DENIED, "Speech journal requires an explicit trusted root:0700 directory fd");
    if (fstatat (self->journal, BACKEND_LOCK, &existing, AT_SYMLINK_NOFOLLOW) < 0) {
        if (errno != ENOENT)
            return backend_errno (error, "Inspect native speech ownership lock path");
        created = TRUE;
    } else if (!journal_metadata (&existing, FALSE) || existing.st_size)
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech refuses a non-regular, linked or nonempty ownership lock before open");
    self->journal_lock = openat (self->journal, BACKEND_LOCK,
        O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (created ? O_CREAT | O_EXCL : 0), 0600);
    if (self->journal_lock < 0)
        return backend_errno (error, "Open native speech ownership lock");
    if (fstat (self->journal_lock, &self->lock_identity) < 0 ||
        !journal_metadata (&self->lock_identity, FALSE) || self->lock_identity.st_size ||
        (!created && !journal_same (&existing, &self->lock_identity)))
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech ownership lock is not a trusted empty root:0600 regular file");
    if (flock (self->journal_lock, LOCK_EX | LOCK_NB) < 0)
        return backend_errno (error, "Acquire native speech ownership lock");
    return journal_absent (self, BACKEND_INTENT, error) && journal_publish (self, "channel-intent", error);
}

static gboolean
component_validate (GObject *owner, const Pecm30SpeechScope *scope, GError **error)
{
    Pecm30SpeechBackend *self = PECM30_SPEECH_BACKEND (owner);

    if (self->step == STEP_IDLE_CLAIM && (self->disposed || self->mode != BACKEND_CLAIMING))
        return backend_error (error, G_IO_ERROR_CLOSED, "Idle speech claim outlived its original owner");
    if (self->mode == BACKEND_CLAIMING && g_get_monotonic_time () >= self->expires)
        return backend_error (error, G_IO_ERROR_TIMED_OUT, "Cold speech claim exceeded its original deadline");
    return backend_physical (self, scope, error) && (!self->journal_owned || journal_validate (self, error)) &&
        pecm30_speech_media_latch_check (self->media_latch, error);
}

static void
source_clear (GSource **source)
{
    if (*source) {
        g_source_destroy (*source);
        g_source_unref (*source);
        *source = NULL;
    }
}

static gboolean
backend_live (Pecm30SpeechBackend *self, GError **error)
{
    if (self->disposed || self->mode == BACKEND_FAULTED || self->mode == BACKEND_RETIRED)
        return backend_error (error, G_IO_ERROR_CLOSED, "Native speech backend is faulted, disposed or retired");
    if ((self->mode == BACKEND_STARTING || self->mode == BACKEND_STOPPING ||
         (self->mode == BACKEND_ACTIVE && self->want_stop)) && g_get_monotonic_time () >= self->expires)
        return backend_error (error, G_IO_ERROR_TIMED_OUT, "Native speech operation exceeded its original deadline");
    return component_validate (G_OBJECT (self), &self->config.scope, error);
}

static gboolean
reservation_owned (Pecm30SpeechBackend *self, GError **error)
{
    g_autoptr(GVariant) state = self->reservation ? pecm30_speech_reservation_snapshot (self->reservation) : NULL;
    gboolean held = FALSE, fault = TRUE, authenticated = FALSE, gate = FALSE;

    if (!self->reservation_held || !state || !g_variant_lookup (state, "owned-observation", "b", &held) ||
        !g_variant_lookup (state, "fault-history", "b", &fault) ||
        !g_variant_lookup (state, "authenticated-user-bus", "b", &authenticated) ||
        !g_variant_lookup (state, "live-media-gate-verified", "b", &gate) || !held || fault || !authenticated || !gate)
        return backend_error (error, G_IO_ERROR_CLOSED, "Native speech no longer owns its authenticated audio reservation");
    return TRUE;
}

static gboolean
route_authorize (GObject *owner, const Pecm30SpeechScope *scope, Pecm30SpeechRouteAction action, GError **error)
{
    Pecm30SpeechBackend *self = PECM30_SPEECH_BACKEND (owner);
    Pecm30SpeechPcmInfo pcm;

    if (!backend_physical (self, scope, error))
        return FALSE;
    if (action == PECM30_SPEECH_ROUTE_MUTE)
        return TRUE;
    if (!backend_live (self, error) || !reservation_owned (self, error) || !self->guard_held ||
        !pecm30_speech_media_guard_check (self->guard, error))
        return FALSE;
    if (action == PECM30_SPEECH_ROUTE_PREPARE &&
        (!kernel_inspect (self, error) || self->kernel.call.phase != PECM30_SPEECH_CALL_IDLE || self->kernel.shared.flags != 23))
        return error && *error ? FALSE : backend_error (error, G_IO_ERROR_INVALID_DATA, "Voice route prepare requires the original idle prepared kernel channel");
    if (action == PECM30_SPEECH_ROUTE_UNMUTE || action == PECM30_SPEECH_ROUTE_RESTORE) {
        if (!pecm30_speech_transport_inspect (self->transport, &self->kernel, error) ||
            !pecm30_speech_pcm_inspect (self->pcm, &pcm, error))
            return FALSE;
        if (action == PECM30_SPEECH_ROUTE_UNMUTE) {
            if (self->want_stop || !self->on_observed || self->kernel.call.phase != PECM30_SPEECH_CALL_ACTIVE ||
                self->kernel.call.call_id != self->expected_call || self->kernel.call.transaction_id != self->expected_transaction ||
                self->kernel.call.last_ack_id != 0xaf20 || self->kernel.call.last_ack_param16 != self->on_param16 ||
                self->kernel.call.last_ack_param32 != self->on_param32 || self->kernel.shared.flags != 31 ||
                self->kernel.usip.write_index != self->parameter_cursor || !pcm.playback_open || !pcm.capture_open ||
                pcm.playback_state != SND_PCM_STATE_RUNNING || pcm.capture_state != SND_PCM_STATE_RUNNING)
                return backend_error (error, G_IO_ERROR_FAILED, "Native speech unmute lacks the current ON ACK and running duplex PCM");
        } else if (self->kernel.call.phase != PECM30_SPEECH_CALL_IDLE || self->kernel.shared.flags != 19 ||
                   pcm.playback_open || pcm.capture_open || !pcm.stop_confirmed)
            return backend_error (error, G_IO_ERROR_FAILED, "Native speech restore lacks RESET and stopped duplex PCM");
    }
    return TRUE;
}

static gboolean
route_checkpoint (GVariant *snapshot, gpointer data, GError **error)
{
    Pecm30SpeechBackend *self = data;
    const gchar *binding = NULL;
    guint32 epoch, generation, output;
    gint32 card;
    g_autoptr(GVariant) controls = NULL;

    if (!backend_live (self, error) || !reservation_owned (self, error) || !self->guard_held ||
        !pecm30_speech_media_guard_check (self->guard, error))
        return FALSE;
    if (!snapshot || !g_variant_is_of_type (snapshot, G_VARIANT_TYPE_VARDICT) ||
        !g_variant_lookup (snapshot, "binding", "&s", &binding) || g_strcmp0 (binding, self->config.scope.binding) ||
        !g_variant_lookup (snapshot, "epoch", "u", &epoch) || epoch != self->config.scope.epoch ||
        !g_variant_lookup (snapshot, "generation", "u", &generation) || generation != self->config.scope.generation ||
        !g_variant_lookup (snapshot, "card", "i", &card) || card != self->card ||
        !g_variant_lookup (snapshot, "output-device", "u", &output) || output != self->config.speech.output_device)
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech route checkpoint does not match its physical card/profile scope");
    controls = g_variant_lookup_value (snapshot, "controls", G_VARIANT_TYPE ("a(suuax)"));
    if (!controls || !g_variant_n_children (controls) || g_variant_n_children (controls) > 256)
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech route checkpoint has no bounded typed control inventory");
    g_clear_pointer (&self->route_snapshot, g_variant_unref);
    self->route_snapshot = g_variant_ref (snapshot);
    return journal_publish (self, "route-before-write", error) &&
        pecm30_speech_media_latch_block (self->media_latch, error);
}

static void
complete_task (GTask *task, const Pecm30SpeechProof *proof, const GError *error)
{
    if (error)
        g_task_return_error (task, g_error_copy (error));
    else
        g_task_return_pointer (task, g_memdup2 (proof, sizeof (*proof)), g_free);
    g_object_unref (task);
}

static void
backend_fault (Pecm30SpeechBackend *self, const GError *error)
{
    g_autoptr(Pecm30SpeechBackend) keep_alive = g_object_ref (self);

    if (self->mode == BACKEND_FAULTED || self->mode == BACKEND_RETIRED)
        return;
    self->mode = BACKEND_FAULTED;
    journal_revoke (self);
    self->want_stop = TRUE;
    self->failure = g_strdup (error->message);
    source_clear (&self->tick);
    source_clear (&self->deadline);
    if (self->route)
        pecm30_speech_route_force_quiet (self->route, NULL);
    if (self->pcm && self->pcm_prepared)
        pecm30_speech_pcm_stop (self->pcm, NULL);
    if (self->fault_handler)
        self->fault_handler (error, self->fault_data);
    if (self->start_task)
        complete_task (g_steal_pointer (&self->start_task), NULL, error);
    while (self->stop_tasks->len)
        complete_task (g_ptr_array_steal_index (self->stop_tasks, self->stop_tasks->len - 1), NULL, error);
}

static void
component_fault (GObject *component, GError *error, gpointer data)
{
    backend_fault (data, error);
}

static void
backend_received (Pecm30SpeechTransport *transport, GBytes *bytes, gpointer data)
{
    Pecm30SpeechBackend *self = data;
    struct pecm30_speech_message message;
    gsize length;
    const guint8 *packet = g_bytes_get_data (bytes, &length);

    if (self->mode == BACKEND_FAULTED || self->disposed)
        return;
    if (pecm30_speech_decode_md (packet, length, &message))
        return;
    if (message.buffer_type == PECM30_SPEECH_MAILBOX && message.message_id == 0xaf20) {
        self->on_observed = TRUE;
        self->on_param16 = message.param16;
        self->on_param32 = message.param32;
    } else if (message.buffer_type == PECM30_SPEECH_MAILBOX && message.message_id == 0xaf21) {
        self->off_observed = TRUE;
        self->off_param16 = message.param16;
        self->off_param32 = message.param32;
    }
}

static BackendCall *
call_new (Pecm30SpeechBackend *self, BackendStep step)
{
    BackendCall *call = g_new0 (BackendCall, 1);

    call->self = g_object_ref (self);
    call->operation = self->operation;
    call->step = step;
    self->pending = TRUE;
    return call;
}

static void
call_free (BackendCall *call)
{
    g_object_unref (call->self);
    g_free (call);
}

static gboolean
call_current (BackendCall *call)
{
    return !call->self->disposed && call->self->mode != BACKEND_FAULTED &&
        call->operation == call->self->operation && call->step == call->self->step && call->self->pending;
}

static gboolean
backend_tick (gpointer data)
{
    g_autoptr(Pecm30SpeechBackend) self = g_object_ref (data);

    source_clear (&self->tick);
    backend_drive (self);
    return G_SOURCE_REMOVE;
}

static void
backend_schedule (Pecm30SpeechBackend *self, guint milliseconds)
{
    source_clear (&self->tick);
    if (self->disposed || self->mode == BACKEND_FAULTED || self->mode == BACKEND_IDLE || self->mode == BACKEND_RETIRED)
        return;
    self->tick = g_timeout_source_new (milliseconds);
    g_source_set_callback (self->tick, backend_tick, g_object_ref (self), g_object_unref);
    g_source_attach (self->tick, self->context);
}

static gboolean
backend_expired (gpointer data)
{
    Pecm30SpeechBackend *self = data;
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
        "Native speech did not finish before its original deadline; durable intent and ownership are retained");

    backend_fault (self, error);
    return G_SOURCE_REMOVE;
}

static void
operation_deadline (Pecm30SpeechBackend *self)
{
    self->expires = g_get_monotonic_time () + (gint64) self->config.scope.timeout_ms * 1000;
    source_clear (&self->deadline);
    self->deadline = g_timeout_source_new (self->config.scope.timeout_ms);
    g_source_set_callback (self->deadline, backend_expired, g_object_ref (self), g_object_unref);
    g_source_attach (self->deadline, self->context);
}

static void
operation_begin (Pecm30SpeechBackend *self, BackendMode mode)
{
    self->operation++;
    self->mode = mode;
    operation_deadline (self);
}

static gboolean
kernel_inspect (Pecm30SpeechBackend *self, GError **error)
{
    if (!pecm30_speech_transport_inspect (self->transport, &self->kernel, error))
        return FALSE;
    if (!(self->kernel.call.flags & PECM30_SPEECH_CALL_MANAGED) || self->kernel.call.timeout_ms != self->config.ack_timeout_ms)
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Native speech no longer owns the managed kernel channel");
    return TRUE;
}

static gboolean
make_proof (Pecm30SpeechBackend *self, gboolean active, Pecm30SpeechProof *proof, GError **error)
{
    Pecm30SpeechPcmInfo pcm = {0};
    Pecm30SpeechRouteInfo route = {0};

    if (!backend_live (self, error) || !kernel_inspect (self, error))
        return FALSE;
    if (active) {
        if (!reservation_owned (self, error) || !pecm30_speech_media_guard_check (self->guard, error) ||
            !pecm30_speech_pcm_inspect (self->pcm, &pcm, error) || !pecm30_speech_route_inspect (self->route, &route, error))
            return FALSE;
        if (!self->on_observed || self->kernel.call.phase != PECM30_SPEECH_CALL_ACTIVE ||
            self->kernel.call.call_id != self->expected_call || self->kernel.call.transaction_id != self->expected_transaction ||
            self->kernel.call.last_ack_id != 0xaf20 || self->kernel.call.last_ack_param16 != self->on_param16 ||
            self->kernel.call.last_ack_param32 != self->on_param32 || self->kernel.shared.flags != 31 ||
            self->kernel.usip.write_index != self->parameter_cursor ||
            route.muted || !route.prepared || !pcm.playback_open || !pcm.capture_open ||
            pcm.playback_state != SND_PCM_STATE_RUNNING || pcm.capture_state != SND_PCM_STATE_RUNNING)
            return backend_error (error, G_IO_ERROR_INVALID_DATA, "Native speech active completion lacks matched ACK and actual streams/route");
    } else if (self->kernel.call.phase != PECM30_SPEECH_CALL_IDLE || self->kernel.shared.flags != 19 ||
               self->kernel.shared.write_index || self->kernel.usip.write_index || self->route || self->pcm ||
               self->reservation_held || self->guard_held)
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Native speech stop completion still has kernel, route, PCM or ownership obligations");
    *proof = (Pecm30SpeechProof) {.call = self->kernel.call, .memory = self->kernel.shared,
        .playback_open = pcm.playback_open, .capture_open = pcm.capture_open,
        .playback_running = active && pcm.playback_state == SND_PCM_STATE_RUNNING,
        .capture_running = active && pcm.capture_state == SND_PCM_STATE_RUNNING,
        .route_enabled = active && !route.muted, .parameters_verified = active};
    return TRUE;
}

static void
clean_complete (Pecm30SpeechBackend *self)
{
    g_autoptr(GError) error = NULL;

    if (!make_proof (self, FALSE, &self->last_stop, &error) || !journal_publish (self, "call-idle", &error)) {
        backend_fault (self, error);
        return;
    }
    self->mode = BACKEND_IDLE;
    self->step = STEP_NONE;
    self->pending = FALSE;
    source_clear (&self->tick);
    source_clear (&self->deadline);
    if (self->start_task)
        complete_task (g_steal_pointer (&self->start_task), &self->last_stop, NULL);
    while (self->stop_tasks->len)
        complete_task (g_ptr_array_steal_index (self->stop_tasks, self->stop_tasks->len - 1), &self->last_stop, NULL);
}

static gboolean
backend_jack (Pecm30SpeechBackend *self, gboolean select_output, GError **error)
{
    guint32 output;

    if (!self->config.follow_jack)
        return TRUE;
    if (!pecm30_speech_pcm_jack_output (self->pcm, &output, error))
        return FALSE;
    if ((output != 1 && output != 4 && output != 8) || (!select_output && output != self->config.speech.output_device))
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Speech jack changed; refusing to switch active profile");
    if (select_output)
        self->config.speech.output_device = output;
    return TRUE;
}

static void
async_done (GObject *source, GAsyncResult *result, gpointer data)
{
    BackendCall *call = data;
    Pecm30SpeechBackend *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) speech_info = NULL;
    Pecm30SpeechTransportInfo prepared_kernel;
    Pecm30SpeechParameterIdentity parameter_identity;
    gboolean success;

    if (call->step == STEP_SESSION)
        success = pecm30_speech_session_finish (PECM30_SPEECH_SESSION (source), result, &error);
    else if (call->step == STEP_IDLE_CLAIM)
        success = pecm30_speech_prepare_claim_idle_finish (PECM30_SPEECH_PREPARE (source), result, &prepared_kernel, &error);
    else if (call->step == STEP_CHANNEL)
        success = pecm30_speech_prepare_finish (PECM30_SPEECH_PREPARE (source), result, &speech_info,
                                               &prepared_kernel, &parameter_identity, &error);
    else if (call->step == STEP_SEND_ON || call->step == STEP_SEND_OFF)
        success = pecm30_speech_transport_send_finish (PECM30_SPEECH_TRANSPORT (source), result, &error);
    else
        success = pecm30_speech_reservation_finish (PECM30_SPEECH_RESERVATION (source), result, &error);
    if (!call_current (call)) {
        call_free (call);
        return;
    }
    self->pending = FALSE;
    if (!success || error) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Native speech component returned no completion proof");
        backend_fault (self, error);
        call_free (call);
        return;
    }
    switch (call->step) {
    case STEP_SESSION: self->step = STEP_CHANNEL; break;
    case STEP_IDLE_CLAIM:
        if (!backend_live (self, &error) || !kernel_inspect (self, &error) ||
            self->kernel.call.flags != PECM30_SPEECH_CALL_MANAGED || self->kernel.call.phase != PECM30_SPEECH_CALL_IDLE ||
            self->kernel.call.call_id || self->kernel.call.transaction_id || self->kernel.call.pending_id ||
            self->kernel.shared.flags != 19 || self->kernel.usip.flags != 19 ||
            self->kernel.shared.write_index || self->kernel.usip.write_index ||
            !journal_publish (self, "channel-idle", &error) || !backend_live (self, &error)) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Fresh speech channel is no longer idle");
            backend_fault (self, error);
        } else {
            self->channel_ready = TRUE;
            self->mode = BACKEND_IDLE;
            self->step = STEP_NONE;
            source_clear (&self->deadline);
            g_signal_emit (self, idle_claimed_signal, 0);
        }
        break;
    case STEP_CHANNEL:
        g_clear_pointer (&self->speech_info, g_bytes_unref);
        self->speech_info = g_steal_pointer (&speech_info);
        self->kernel = prepared_kernel;
        self->parameter_identity = parameter_identity;
        self->parameter_cursor = prepared_kernel.usip.write_index;
        self->channel_ready = TRUE;
        self->step = STEP_RESERVE;
        break;
    case STEP_RESERVE: self->reservation_held = TRUE; self->step = STEP_START_CHECK; break;
    case STEP_START_CHECK: self->step = STEP_GUARD; break;
    case STEP_SEND_ON: self->step = STEP_WAIT_ON; break;
    case STEP_ACTIVE_CHECK:
        if (self->want_stop)
            self->step = STEP_STOP_CHECK;
        else if (!backend_jack (self, FALSE, &error) || !pecm30_speech_route_set_muted (self->route, FALSE, &error) ||
                 !make_proof (self, TRUE, &self->active_proof, &error) ||
                 !journal_publish (self, "call-active", &error))
            backend_fault (self, error);
        else {
            self->mode = BACKEND_ACTIVE;
            self->step = STEP_ACTIVE;
            source_clear (&self->deadline);
            complete_task (g_steal_pointer (&self->start_task), &self->active_proof, NULL);
        }
        break;
    case STEP_STOP_CHECK: self->step = STEP_SEND_OFF; break;
    case STEP_SEND_OFF: self->step = STEP_WAIT_OFF; break;
    case STEP_RELEASE:
        self->reservation_held = FALSE;
        if (self->guard_held && !pecm30_speech_media_guard_release (self->guard, &error))
            backend_fault (self, error);
        else {
            self->guard_held = FALSE;
            g_clear_pointer (&self->guard, pecm30_speech_media_guard_free);
            g_clear_object (&self->reservation);
            g_clear_object (&self->session);
            clean_complete (self);
        }
        break;
    default: break;
    }
    backend_schedule (self, self->mode == BACKEND_ACTIVE && !self->want_stop ? 1000 : 1);
    call_free (call);
}

static gboolean
refresh_parameters (Pecm30SpeechBackend *self, GError **error)
{
    g_autoptr(GBytes) parameters = NULL;
    struct pecm30_speech_shm_request copied;
    guint8 encoded[PECM30_SPEECH_INFO_SIZE];
    gsize length;
    const guint8 *bytes;

    if (!kernel_inspect (self, error) || self->kernel.call.phase != PECM30_SPEECH_CALL_IDLE ||
        self->kernel.shared.flags != 19 || self->kernel.usip.write_index)
        return error && *error ? FALSE : backend_error (error, G_IO_ERROR_BUSY, "Repeated speech start requires the original reset channel");
    if (!pecm30_speech_parameter_pool_select (self->config.parameters, self->config.speech.output_device, self->config.volume,
                                             &parameters, &self->parameter_identity, error) ||
        !journal_publish (self, "parameter-copy-intent", error) ||
        !pecm30_speech_transport_copy_parameters (self->transport, parameters, 0, &copied, error))
        return FALSE;
    bytes = g_bytes_get_data (parameters, &length);
    if (pecm30_speech_info_encode (&self->config.speech, self->config.scope.epoch, self->config.scope.generation,
                                   &copied, bytes, length, encoded, sizeof (encoded)))
        return backend_error (error, G_IO_ERROR_INVALID_DATA, "Repeated speech parameters lack a valid scoped copy receipt");
    g_clear_pointer (&self->speech_info, g_bytes_unref);
    self->speech_info = g_bytes_new (encoded, sizeof (encoded));
    self->parameter_cursor = copied.next_index;
    return kernel_inspect (self, error) && self->kernel.shared.flags == 23 &&
        self->kernel.usip.write_index == copied.next_index;
}

static gboolean
cancel_current (Pecm30SpeechBackend *self, GError **error)
{
    struct pecm30_speech_call_request receipt;

    if (self->cancelling)
        return TRUE;
    if (!journal_publish (self, "cancel-intent", error) ||
        !pecm30_speech_transport_cancel (self->transport, self->kernel.call.call_id, self->kernel.call.transaction_id, &receipt, error))
        return FALSE;
    self->cancelling = TRUE;
    return TRUE;
}

static void
backend_drive (Pecm30SpeechBackend *self)
{
    g_autoptr(Pecm30SpeechBackend) keep_alive = g_object_ref (self);
    g_autoptr(GError) error = NULL;
    Pecm30SpeechPcmMediaInfo media;

    if (!backend_live (self, &error))
        goto failed;
    if (self->pending)
        return;
    switch (self->step) {
    case STEP_SESSION:
        pecm30_speech_session_resolve (self->session, NULL, async_done, call_new (self, STEP_SESSION));
        return;
    case STEP_IDLE_CLAIM:
    case STEP_CHANNEL:
        if (!self->channel_ready) {
            if (!journal_claim (self, &error))
                goto failed;
            self->prepare = pecm30_speech_prepare_new (self->transport, self->config.parameters, &self->config.scope,
                self->config.volume, self->config.ack_timeout_ms, &self->config.speech, &error);
            if (!self->prepare)
                goto failed;
            g_signal_connect_object (self->prepare, "fault", G_CALLBACK (component_fault), self, 0);
            if (self->step == STEP_IDLE_CLAIM)
                pecm30_speech_prepare_claim_idle (self->prepare, async_done, call_new (self, STEP_IDLE_CLAIM));
            else
                pecm30_speech_prepare_run (self->prepare, async_done, call_new (self, STEP_CHANNEL));
            return;
        }
        if (!backend_jack (self, TRUE, &error) || !refresh_parameters (self, &error))
            goto failed;
        self->step = STEP_RESERVE;
        break;
    case STEP_RESERVE:
        if (self->want_stop) {
            if (!kernel_inspect (self, &error) || !cancel_current (self, &error))
                goto failed;
            self->step = STEP_RESET;
            break;
        }
        g_main_context_push_thread_default (self->context);
        self->reservation = pecm30_speech_reservation_new_for_session (G_OBJECT (self), &self->config.scope,
            self->session, self->config.user_bus_helper, self->card, component_validate, &error);
        g_main_context_pop_thread_default (self->context);
        if (!self->reservation)
            goto failed;
        g_signal_connect_object (self->reservation, "fault", G_CALLBACK (component_fault), self, 0);
        pecm30_speech_reservation_acquire (self->reservation, NULL, async_done, call_new (self, STEP_RESERVE));
        return;
    case STEP_START_CHECK:
        pecm30_speech_reservation_check_media_gate (self->reservation, TRUE, NULL, async_done, call_new (self, STEP_START_CHECK));
        return;
    case STEP_GUARD:
        if (!self->guard) {
            self->guard = pecm30_speech_media_guard_new (G_OBJECT (self), &self->config.scope, component_validate, &error);
            if (!self->guard)
                goto failed;
        }
        if (!self->guard_held && !pecm30_speech_media_guard_try_acquire (self->guard, &error)) {
            if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_BUSY)) {
                backend_schedule (self, 10);
                return;
            }
            goto failed;
        }
        self->guard_held = TRUE;
        if (!reservation_owned (self, &error) || !pecm30_speech_pcm_media_idle (self->pcm, &media, &error))
            goto failed;
        if (self->want_stop) {
            if (!kernel_inspect (self, &error) || !cancel_current (self, &error))
                goto failed;
            self->step = STEP_RESET;
            break;
        }
        {
            int card, device;

            if (!pecm30_speech_pcm_probe (self->pcm, &card, &device, &error) || !backend_jack (self, FALSE, &error))
                goto failed;
            self->route = pecm30_speech_route_new (G_OBJECT (self), &self->config.scope, card,
                self->config.speech.output_device, route_authorize, &error);
        }
        if (!self->route || !pecm30_speech_route_set_checkpoint (self->route, route_checkpoint, self, &error) ||
            !pecm30_speech_route_prepare (self->route, &error) ||
            !journal_publish (self, "pcm-prepare-intent", &error) || !pecm30_speech_pcm_prepare (self->pcm, &error))
            goto failed;
        self->route_prepared = self->pcm_prepared = TRUE;
        if (!pecm30_speech_pcm_media_idle (self->pcm, &media, &error) ||
            !journal_publish (self, "pcm-start-intent", &error) || !pecm30_speech_pcm_start (self->pcm, &error))
            goto failed;
        self->step = STEP_SEND_ON;
        break;
    case STEP_SEND_ON:
        if (!kernel_inspect (self, &error))
            goto failed;
        if (self->want_stop) {
            if (!cancel_current (self, &error))
                goto failed;
            self->step = STEP_RESET;
            break;
        }
        if (self->kernel.call.call_id == G_MAXUINT64 || self->kernel.call.transaction_id == G_MAXUINT64) {
            backend_error (&error, G_IO_ERROR_NO_SPACE, "Speech kernel call or transaction sequence is exhausted");
            goto failed;
        }
        self->expected_call = self->kernel.call.call_id + 1;
        self->expected_transaction = self->kernel.call.transaction_id + 1;
        if (!backend_jack (self, FALSE, &error) || !journal_publish (self, "on-intent", &error))
            goto failed;
        {
            gsize length;
            const guint8 *bytes = g_bytes_get_data (self->speech_info, &length);
            struct pecm30_speech_message message = {.buffer_type = PECM30_SPEECH_PAYLOAD, .message_id = PECM30_SPEECH_ON,
                .payload_type = PECM30_SPEECH_INFO_PAYLOAD_TYPE, .payload_size = length, .payload = bytes};

            pecm30_speech_transport_send (self->transport, &message, NULL, async_done, call_new (self, STEP_SEND_ON));
        }
        return;
    case STEP_WAIT_ON:
        if (!kernel_inspect (self, &error))
            goto inspect_failed;
        if (self->want_stop && !cancel_current (self, &error))
            goto failed;
        if (!kernel_inspect (self, &error))
            goto inspect_failed;
        if (self->kernel.call.phase == PECM30_SPEECH_CALL_CANCEL_RESET_REQUIRED) {
            self->step = STEP_RESET;
            break;
        }
        if (self->kernel.call.phase != PECM30_SPEECH_CALL_ACTIVE || !self->on_observed) {
            backend_schedule (self, 10);
            return;
        }
        if (self->kernel.call.call_id != self->expected_call || self->kernel.call.transaction_id != self->expected_transaction ||
            self->kernel.call.last_ack_id != 0xaf20 || self->kernel.call.last_ack_param16 != self->on_param16 ||
            self->kernel.call.last_ack_param32 != self->on_param32) {
            backend_error (&error, G_IO_ERROR_INVALID_DATA, "Speech ON completion does not match the delivered ACK and kernel transaction");
            goto failed;
        }
        self->step = self->want_stop ? STEP_STOP_CHECK : STEP_ACTIVE_CHECK;
        break;
    case STEP_ACTIVE_CHECK:
        pecm30_speech_reservation_check (self->reservation, NULL, async_done, call_new (self, STEP_ACTIVE_CHECK));
        return;
    case STEP_ACTIVE:
        if (self->want_stop) {
            if (self->operation == G_MAXUINT64) {
                backend_error (&error, G_IO_ERROR_NO_SPACE, "Native speech operation sequence is exhausted");
                goto failed;
            }
            self->operation++;
            self->mode = BACKEND_STOPPING;
            self->step = STEP_STOP_CHECK;
            break;
        }
        if (!backend_jack (self, FALSE, &error) || !make_proof (self, TRUE, &self->active_proof, &error))
            goto failed;
        pecm30_speech_reservation_check (self->reservation, NULL, async_done, call_new (self, STEP_ACTIVE));
        return;
    case STEP_STOP_CHECK:
        if (self->route && !pecm30_speech_route_set_muted (self->route, TRUE, &error))
            goto failed;
        if (!kernel_inspect (self, &error) || !cancel_current (self, &error))
            goto failed;
        pecm30_speech_reservation_check (self->reservation, NULL, async_done, call_new (self, STEP_STOP_CHECK));
        return;
    case STEP_SEND_OFF:
        if (!kernel_inspect (self, &error))
            goto inspect_failed;
        if (self->kernel.call.phase != PECM30_SPEECH_CALL_ACTIVE || self->kernel.call.call_id != self->expected_call ||
            self->kernel.call.transaction_id == G_MAXUINT64) {
            backend_error (&error, G_IO_ERROR_INVALID_DATA, "Speech OFF requires the original active managed call");
            goto failed;
        }
        self->expected_transaction = self->kernel.call.transaction_id + 1;
        if (!journal_publish (self, "off-intent", &error))
            goto failed;
        {
            struct pecm30_speech_message message = {.buffer_type = PECM30_SPEECH_MAILBOX, .message_id = PECM30_SPEECH_OFF};

            pecm30_speech_transport_send (self->transport, &message, NULL, async_done, call_new (self, STEP_SEND_OFF));
        }
        return;
    case STEP_WAIT_OFF:
        if (!kernel_inspect (self, &error))
            goto inspect_failed;
        if (self->kernel.call.phase != PECM30_SPEECH_CALL_RESET_REQUIRED || !self->off_observed) {
            backend_schedule (self, 10);
            return;
        }
        if (self->kernel.call.call_id != self->expected_call || self->kernel.call.transaction_id != self->expected_transaction ||
            self->kernel.call.last_ack_id != 0xaf21 || self->kernel.call.last_ack_param16 != self->off_param16 ||
            self->kernel.call.last_ack_param32 != self->off_param32) {
            backend_error (&error, G_IO_ERROR_INVALID_DATA, "Speech OFF completion does not match the delivered ACK and kernel transaction");
            goto failed;
        }
        self->step = STEP_RESET;
        break;
    case STEP_RESET:
        if (!kernel_inspect (self, &error))
            goto inspect_failed;
        if (!journal_publish (self, "reset-intent", &error))
            goto failed;
        {
            struct pecm30_speech_call_request receipt;

            if (!pecm30_speech_transport_reset (self->transport, self->kernel.call.call_id,
                                               self->kernel.call.transaction_id, &receipt, &error))
                goto failed;
        }
        self->step = STEP_CLEANUP;
        break;
    case STEP_CLEANUP:
        if (self->pcm_prepared && (!journal_publish (self, "pcm-stop-intent", &error) ||
                                  !pecm30_speech_pcm_stop (self->pcm, &error)))
            goto failed;
        if (self->route_prepared && (!journal_publish (self, "route-restore-intent", &error) ||
                                    !pecm30_speech_route_restore (self->route, &error)))
            goto failed;
        self->route_prepared = self->pcm_prepared = FALSE;
        if (pecm30_speech_media_latch_owned (self->media_latch) &&
            (!journal_publish (self, "media-unblock-intent", &error) ||
             !pecm30_speech_media_latch_clear (self->media_latch, &error)))
            goto failed;
        g_clear_pointer (&self->route, pecm30_speech_route_free);
        g_clear_pointer (&self->pcm, pecm30_speech_pcm_free);
        if (self->reservation_held) {
            self->step = STEP_RELEASE;
            pecm30_speech_reservation_release (self->reservation, NULL, async_done, call_new (self, STEP_RELEASE));
            return;
        }
        g_clear_object (&self->session);
        clean_complete (self);
        return;
    default: return;
    }
    backend_schedule (self, 1);
    return;
inspect_failed:
    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_BUSY)) {
        backend_schedule (self, 10);
        return;
    }
failed:
    if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Native speech state machine could not prove its next transition");
    backend_fault (self, error);
}

static gboolean
native_validate (gpointer data, const Pecm30SpeechScope *scope, GError **error)
{
    Pecm30SpeechBackend *self = data;

    return backend_physical (self, scope, error) && backend_live (self, error);
}

gboolean
pecm30_speech_backend_begin_idle_claim (Pecm30SpeechBackend *self, GError **error)
{
    if (!native_validate (self, &self->config.scope, error))
        return FALSE;
    if (self->mode != BACKEND_NEW || self->operation || self->pending || self->retire_requested)
        return backend_error (error, G_IO_ERROR_BUSY, "Only a fresh cold speech owner may begin an idle claim");
    operation_begin (self, BACKEND_CLAIMING);
    self->step = STEP_IDLE_CLAIM;
    backend_schedule (self, 1);
    return TRUE;
}

static GTask *
native_task (Pecm30SpeechBackend *self, gpointer tag, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task;
    gboolean own = self->thread == g_thread_self ();

    if (own)
        g_main_context_push_thread_default (self->context);
    task = g_task_new (self, NULL, callback, user_data);
    if (own)
        g_main_context_pop_thread_default (self->context);
    g_task_set_check_cancellable (task, FALSE);
    g_task_set_source_tag (task, tag);
    return task;
}

static void
native_start (gpointer data, const Pecm30SpeechScope *scope, GAsyncReadyCallback callback, gpointer user_data)
{
    Pecm30SpeechBackend *self = data;
    GTask *task = native_task (self, native_start, callback, user_data);
    g_autoptr(GError) error = NULL;
    int card, device;

    if (!native_validate (self, scope, &error) || self->retire_requested || self->operation == G_MAXUINT64 ||
        (self->config.follow_jack && !self->channel_ready) ||
        (self->mode != BACKEND_NEW && self->mode != BACKEND_IDLE) || self->start_task) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_BUSY, "Native speech start cannot replace a pending, active or retiring owner");
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    self->start_task = task;
    self->want_stop = self->cancelling = self->on_observed = self->off_observed = FALSE;
    operation_begin (self, BACKEND_STARTING);
    self->pcm = pecm30_speech_pcm_new (G_OBJECT (self), scope, self->config.speech.sample_rate, component_validate, &error);
    g_main_context_push_thread_default (self->context);
    self->session = pecm30_speech_session_new (self->config.system_bus, scope->timeout_ms, &error);
    g_main_context_pop_thread_default (self->context);
    if (!self->pcm || !self->session || !pecm30_speech_pcm_probe (self->pcm, &card, &device, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Native speech could not discover its real Hostless card");
        backend_fault (self, error);
        return;
    }
    self->card = card;
    g_signal_connect_object (self->session, "fault", G_CALLBACK (component_fault), self, 0);
    self->step = STEP_SESSION;
    backend_schedule (self, 1);
}

static void
native_request_stop (gpointer data)
{
    Pecm30SpeechBackend *self = data;

    if (self->thread != g_thread_self () || self->disposed || self->mode == BACKEND_FAULTED || self->mode == BACKEND_RETIRED)
        return;
    if (!self->want_stop && self->mode == BACKEND_ACTIVE)
        operation_deadline (self);
    self->want_stop = TRUE;
    if (self->mode == BACKEND_ACTIVE || self->mode == BACKEND_STARTING)
        backend_schedule (self, 1);
}

static void
native_stop (gpointer data, const Pecm30SpeechScope *scope, const Pecm30SpeechProof *active,
             GAsyncReadyCallback callback, gpointer user_data)
{
    Pecm30SpeechBackend *self = data;
    GTask *task = native_task (self, native_stop, callback, user_data);
    g_autoptr(GError) error = NULL;

    if (!native_validate (self, scope, &error) || !active || !active->call.call_id ||
        active->call.call_id != self->active_proof.call.call_id ||
        active->call.transaction_id != self->active_proof.call.transaction_id ||
        (self->mode != BACKEND_ACTIVE && self->mode != BACKEND_STOPPING && self->mode != BACKEND_IDLE)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Native speech stop does not name the original active call");
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    if (self->mode == BACKEND_IDLE) {
        Pecm30SpeechProof proof;

        if (make_proof (self, FALSE, &proof, &error))
            complete_task (task, &proof, NULL);
        else
            complete_task (task, NULL, error);
        return;
    }
    g_ptr_array_add (self->stop_tasks, task);
    native_request_stop (self);
}

static gboolean
native_finish (Pecm30SpeechBackend *self, GAsyncResult *result, gpointer tag, Pecm30SpeechProof *proof, GError **error)
{
    g_autofree Pecm30SpeechProof *value = NULL;

    if (!proof || !g_task_is_valid (result, self) || !g_async_result_is_tagged (result, tag))
        return backend_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Native speech completion belongs to another operation");
    value = g_task_propagate_pointer (G_TASK (result), error);
    if (!value || !backend_live (self, error))
        return FALSE;
    *proof = *value;
    return TRUE;
}

static gboolean
native_start_finish (gpointer data, GAsyncResult *result, Pecm30SpeechProof *proof, GError **error)
{
    return native_finish (data, result, native_start, proof, error);
}

static gboolean
native_stop_finish (gpointer data, GAsyncResult *result, Pecm30SpeechProof *proof, GError **error)
{
    return native_finish (data, result, native_stop, proof, error);
}

static void
native_set_fault_handler (gpointer data, Pecm30SpeechBackendFault handler, gpointer user_data)
{
    Pecm30SpeechBackend *self = data;

    self->fault_handler = handler;
    self->fault_data = user_data;
}

const Pecm30SpeechBackendOps *
pecm30_speech_backend_get_ops (void)
{
    static const Pecm30SpeechBackendOps ops = {
        .validate = native_validate, .start = native_start, .start_finish = native_start_finish,
        .request_stop = native_request_stop, .stop = native_stop, .stop_finish = native_stop_finish,
        .set_fault_handler = native_set_fault_handler,
    };

    return &ops;
}

static gboolean
backend_retire (Pecm30SpeechBackend *self, GError **error)
{
    struct pecm30_speech_call_request receipt;
    g_autoptr(GVariant) status = NULL;
    gboolean uncertain = TRUE;

    if (!backend_live (self, error) || self->mode != BACKEND_IDLE || self->pending || self->start_task ||
        self->stop_tasks->len || !self->channel_ready || self->reservation_held || self->guard_held || self->pcm || self->route)
        return error && *error ? FALSE : backend_error (error, G_IO_ERROR_BUSY, "Native speech retirement requires a fully stopped original owner");
    self->retire_requested = TRUE;
    journal_revoke (self);
    if (!kernel_inspect (self, error) || !journal_publish (self, "channel-release-intent", error) ||
        !pecm30_speech_transport_release (self->transport, self->kernel.call.call_id, self->kernel.call.transaction_id, &receipt, error))
        return FALSE;
    pecm30_speech_transport_close (self->transport);
    status = pecm30_speech_transport_snapshot (self->transport);
    if (!g_variant_lookup (status, "uncertain", "b", &uncertain) || uncertain)
        return backend_error (error, G_IO_ERROR_FAILED, "Native speech channel close remains uncertain after release");
    g_clear_object (&self->prepare);
    self->kernel.call = receipt;
    if (!journal_publish (self, "channel-retired", error) || !journal_validate (self, error) ||
        unlinkat (self->journal, BACKEND_INTENT, 0) < 0 || fsync (self->journal) < 0)
        return error && *error ? FALSE : backend_errno (error, "Remove normally retired speech intent");
    self->journal_owned = FALSE;
    self->channel_ready = FALSE;
    self->mode = BACKEND_RETIRED;
    return TRUE;
}

gboolean
pecm30_speech_backend_release_returned (Pecm30SpeechBackend *self)
{
    return self->retire_requested && self->transport && pecm30_speech_transport_release_returned (self->transport);
}

gboolean
pecm30_speech_backend_retire (Pecm30SpeechBackend *self, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (backend_retire (self, &failure))
        return TRUE;
    if (!failure)
        failure = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Native speech retirement has no verified completion");
    if (self->retire_requested && !g_error_matches (failure, G_IO_ERROR, G_IO_ERROR_BUSY))
        backend_fault (self, failure);
    g_propagate_error (error, g_steal_pointer (&failure));
    return FALSE;
}

GVariant *
pecm30_speech_backend_snapshot (Pecm30SpeechBackend *self)
{
    const gchar *modes[] = {"new", "starting", "active", "stopping", "idle", "faulted", "retired", "claiming-idle"};
    GVariantBuilder state;

    g_variant_builder_init (&state, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&state, "{sv}", "phase", g_variant_new_string (modes[self->mode]));
    g_variant_builder_add (&state, "{sv}", "step", g_variant_new_uint32 (self->step));
    g_variant_builder_add (&state, "{sv}", "channel-prepared", g_variant_new_boolean (self->channel_ready));
    g_variant_builder_add (&state, "{sv}", "durable-intent", g_variant_new_boolean (self->journal_owned));
    g_variant_builder_add (&state, "{sv}", "journal-touched", g_variant_new_boolean (self->journal_touched));
    g_variant_builder_add (&state, "{sv}", "durable-media-block", g_variant_new_boolean (pecm30_speech_media_latch_owned (self->media_latch)));
    g_variant_builder_add (&state, "{sv}", "reservation-held", g_variant_new_boolean (self->reservation_held));
    g_variant_builder_add (&state, "{sv}", "media-guard-held", g_variant_new_boolean (self->guard_held));
    g_variant_builder_add (&state, "{sv}", "stop-requested", g_variant_new_boolean (self->want_stop));
    g_variant_builder_add (&state, "{sv}", "retire-requested", g_variant_new_boolean (self->retire_requested));
    g_variant_builder_add (&state, "{sv}", "hardware-validated", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&state, "{sv}", "ims-registration-proved", g_variant_new_boolean (FALSE));
    if (self->failure)
        g_variant_builder_add (&state, "{sv}", "failure", g_variant_new_string (self->failure));
    return g_variant_ref_sink (g_variant_builder_end (&state));
}

static void
pecm30_speech_backend_dispose (GObject *object)
{
    Pecm30SpeechBackend *self = PECM30_SPEECH_BACKEND (object);
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED,
        "Native speech owner disposed without a new physical completion proof; intent is retained");

    self->disposed = TRUE;
    journal_revoke (self);
    self->fault_handler = NULL;
    self->fault_data = NULL;
    source_clear (&self->tick);
    source_clear (&self->deadline);
    if (self->start_task)
        complete_task (g_steal_pointer (&self->start_task), NULL, error);
    while (self->stop_tasks->len)
        complete_task (g_ptr_array_steal_index (self->stop_tasks, self->stop_tasks->len - 1), NULL, error);
    g_clear_pointer (&self->route, pecm30_speech_route_free);
    g_clear_pointer (&self->pcm, pecm30_speech_pcm_free);
    g_clear_object (&self->prepare);
    g_clear_object (&self->transport);
    g_clear_object (&self->reservation);
    g_clear_object (&self->session);
    g_clear_pointer (&self->guard, pecm30_speech_media_guard_free);
    g_clear_object (&self->config.parameters);
    g_clear_object (&self->config.system_bus);
    G_OBJECT_CLASS (pecm30_speech_backend_parent_class)->dispose (object);
}

static void
pecm30_speech_backend_finalize (GObject *object)
{
    Pecm30SpeechBackend *self = PECM30_SPEECH_BACKEND (object);

    if (self->journal_lock >= 0)
        close (self->journal_lock);
    if (self->journal >= 0)
        close (self->journal);
    g_clear_pointer (&self->media_latch, pecm30_speech_media_latch_free);
    g_weak_ref_clear (&self->owner);
    g_thread_unref (self->thread);
    g_main_context_unref (self->context);
    g_ptr_array_unref (self->stop_tasks);
    g_clear_pointer (&self->route_snapshot, g_variant_unref);
    g_clear_pointer (&self->speech_info, g_bytes_unref);
    g_free ((gchar *) self->config.scope.binding);
    g_free ((gchar *) self->config.user_bus_helper);
    g_free ((gchar *) self->config.media_directory_path);
    g_free (self->record);
    g_free (self->nonce);
    g_free (self->failure);
    G_OBJECT_CLASS (pecm30_speech_backend_parent_class)->finalize (object);
}

static void
pecm30_speech_backend_class_init (Pecm30SpeechBackendClass *klass)
{
    idle_claimed_signal = g_signal_new ("idle-claimed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                                        NULL, NULL, NULL, G_TYPE_NONE, 0);
    G_OBJECT_CLASS (klass)->dispose = pecm30_speech_backend_dispose;
    G_OBJECT_CLASS (klass)->finalize = pecm30_speech_backend_finalize;
}

static void
pecm30_speech_backend_init (Pecm30SpeechBackend *self)
{
    g_weak_ref_init (&self->owner, NULL);
    self->thread = g_thread_ref (g_thread_self ());
    self->context = g_main_context_ref_thread_default ();
    self->stop_tasks = g_ptr_array_new_with_free_func (g_object_unref);
    self->journal = self->journal_lock = self->ownership_receipt = -1;
}

Pecm30SpeechBackend *
pecm30_speech_backend_new (GObject *owner, const Pecm30SpeechBackendConfig *config,
                           Pecm30SpeechTransportValidate validate, GError **error)
{
    Pecm30SpeechBackend *self;

    if (!G_IS_OBJECT (owner) || !config || !config->scope.binding || !config->scope.binding[0] ||
        !config->scope.epoch || !config->scope.generation || config->scope.timeout_ms < 100 || config->scope.timeout_ms > 120000 ||
        !G_IS_DBUS_CONNECTION (config->system_bus) || !PECM30_IS_SPEECH_PARAMETER_POOL (config->parameters) ||
        !config->user_bus_helper || !g_path_is_absolute (config->user_bus_helper) || config->journal_directory < 0 || config->media_directory < 0 ||
        g_strcmp0 (config->media_directory_path, PECM30_MEDIA_GATE_DIRECTORY) ||
        !validate || config->volume > 6 || config->ack_timeout_ms < 100 || config->ack_timeout_ms > 30000 ||
        (config->follow_jack && (config->speech.output_device != 1 || config->speech.sample_rate != 48000 || config->volume)) ||
        config->speech.application || config->speech.loopback_flags || config->speech.loopback_delay ||
        config->speech.dual_smartpa || config->speech.smartpa_echo_ref || config->speech.smartpa_delay_us ||
        (config->speech.output_device != 1 && config->speech.output_device != 2 && config->speech.output_device != 4 && config->speech.output_device != 8) ||
        (config->speech.sample_rate != 8000 && config->speech.sample_rate != 16000 &&
         config->speech.sample_rate != 32000 && config->speech.sample_rate != 48000)) {
        backend_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Native speech requires an explicit physical/session/parameter/journal configuration");
        return NULL;
    }
    self = g_object_new (PECM30_TYPE_SPEECH_BACKEND, NULL);
    self->config = *config;
    self->config.scope.binding = g_strdup (config->scope.binding);
    self->config.user_bus_helper = g_strdup (config->user_bus_helper);
    self->config.media_directory_path = g_strdup (config->media_directory_path);
    self->config.system_bus = g_object_ref (config->system_bus);
    self->config.parameters = g_object_ref (config->parameters);
    self->validate = validate;
    self->nonce = g_uuid_string_random ();
    g_weak_ref_set (&self->owner, owner);
    self->journal = fcntl (config->journal_directory, F_DUPFD_CLOEXEC, 3);
    if (self->journal < 0) {
        backend_errno (error, "Duplicate explicit native speech journal directory");
        g_object_unref (self);
        return NULL;
    }
    self->media_latch = pecm30_speech_media_latch_new (config->media_directory, config->media_directory_path,
        config->media_group, self->nonce, error);
    if (!self->media_latch) {
        g_object_unref (self);
        return NULL;
    }
    self->transport = pecm30_speech_transport_new (G_OBJECT (self), &self->config.scope, component_validate, error);
    if (!self->transport) {
        g_object_unref (self);
        return NULL;
    }
    g_signal_connect_object (self->transport, "packet", G_CALLBACK (backend_received), self, 0);
    g_signal_connect_object (self->transport, "fault", G_CALLBACK (component_fault), self, 0);
    return self;
}

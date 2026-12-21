#include "pecm30-speech-media-guard.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define MEDIA_GUARD_DIRECTORY "/run/pecm30-audio"
#define MEDIA_GUARD_FILE "route.lock"

typedef enum { GUARD_NEW, GUARD_WAITING, GUARD_HELD, GUARD_FAULTED, GUARD_RELEASED } GuardMode;

struct _Pecm30SpeechMediaGuard {
    GWeakRef owner;
    GThread *thread;
    Pecm30SpeechScope scope;
    Pecm30SpeechMediaGuardValidate validate;
    int directory;
    int descriptor;
    gid_t audio_group;
    struct stat directory_identity;
    struct stat file_identity;
    GuardMode mode;
    gboolean locked;
    gboolean delivered;
    GError *failure;
};

static gboolean
guard_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static gboolean
guard_errno (GError **error, const gchar *operation)
{
    int saved = errno;

    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", operation, g_strerror (saved));
    return FALSE;
}

static void
guard_close (Pecm30SpeechMediaGuard *self)
{
    if (self->descriptor >= 0) {
        int descriptor = self->descriptor;

        self->descriptor = -1;
        close (descriptor);
    }
    if (self->directory >= 0) {
        int directory = self->directory;

        self->directory = -1;
        close (directory);
    }
    self->locked = FALSE;
}

static gboolean
guard_fail (Pecm30SpeechMediaGuard *self, GError *failure, GError **error)
{
    if (!self->failure)
        self->failure = g_error_copy (failure);
    self->mode = GUARD_FAULTED;
    if (!self->delivered)
        guard_close (self);
    g_propagate_error (error, failure);
    return FALSE;
}

static gboolean
guard_thread (Pecm30SpeechMediaGuard *self, GError **error)
{
    return self->thread == g_thread_self () || guard_error (error, G_IO_ERROR_FAILED, "Media guard belongs to another thread");
}

static gboolean
guard_validate (Pecm30SpeechMediaGuard *self, GError **error)
{
    g_autoptr(GObject) owner = g_weak_ref_get (&self->owner);

    if (!owner || !self->validate (owner, &self->scope, error) || (error && *error)) {
        if (error && !*error)
            guard_error (error, G_IO_ERROR_CLOSED, "Media guard physical provider is stale");
        return FALSE;
    }
    return TRUE;
}

static gboolean
guard_same (const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino && first->st_mode == second->st_mode &&
        first->st_uid == second->st_uid && first->st_gid == second->st_gid && first->st_nlink == second->st_nlink &&
        first->st_size == second->st_size;
}

static gboolean
guard_metadata (Pecm30SpeechMediaGuard *self, gboolean initial, GError **error)
{
    struct stat directory, file, named_directory, named_file;

    if (fstat (self->directory, &directory) < 0 || fstat (self->descriptor, &file) < 0 ||
        lstat (MEDIA_GUARD_DIRECTORY, &named_directory) < 0 ||
        fstatat (self->directory, MEDIA_GUARD_FILE, &named_file, AT_SYMLINK_NOFOLLOW) < 0)
        return guard_errno (error, "Read media guard identities");
    if (!S_ISDIR (directory.st_mode) || directory.st_uid || directory.st_gid != self->audio_group ||
        (directory.st_mode & 07777) != 0750 || !S_ISREG (file.st_mode) || file.st_uid ||
        file.st_gid != self->audio_group || (file.st_mode & 07777) != 0640 || file.st_nlink != 1 || file.st_size ||
        !guard_same (&directory, &named_directory) || !guard_same (&file, &named_file))
        return guard_error (error, G_IO_ERROR_INVALID_DATA, "Media guard must be the root:audio 0750 directory and single-link 0640 empty file");
    if (initial) {
        self->directory_identity = directory;
        self->file_identity = file;
    } else if (!guard_same (&directory, &self->directory_identity) || !guard_same (&file, &self->file_identity)) {
        return guard_error (error, G_IO_ERROR_INVALID_DATA, "Media guard inode or policy changed while in use");
    }
    return TRUE;
}

static gboolean
guard_open (Pecm30SpeechMediaGuard *self, GError **error)
{
    struct group group, *found = NULL;
    gchar buffer[16384];
    int result;

    result = getgrnam_r ("audio", &group, buffer, sizeof (buffer), &found);
    if (result || !found) {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Cannot resolve the installed audio group: %s",
                     result ? g_strerror (result) : "not found");
        return FALSE;
    }
    self->audio_group = found->gr_gid;
    self->directory = open (MEDIA_GUARD_DIRECTORY, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (self->directory < 0)
        return guard_errno (error, "Open installed media guard directory");
    self->descriptor = openat (self->directory, MEDIA_GUARD_FILE, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (self->descriptor < 0)
        return guard_errno (error, "Open installed media guard file");
    return guard_metadata (self, TRUE, error);
}

Pecm30SpeechMediaGuard *
pecm30_speech_media_guard_new (GObject *owner, const Pecm30SpeechScope *scope,
                              Pecm30SpeechMediaGuardValidate validate, GError **error)
{
    Pecm30SpeechMediaGuard *self;

    if (!G_IS_OBJECT (owner) || !scope || !scope->binding || !*scope->binding || !scope->epoch || !scope->generation || !validate) {
        guard_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Invalid media guard owner or physical scope");
        return NULL;
    }
    self = g_new0 (Pecm30SpeechMediaGuard, 1);
    g_weak_ref_init (&self->owner, owner);
    self->thread = g_thread_ref (g_thread_self ());
    self->scope = *scope;
    self->scope.binding = g_strdup (scope->binding);
    self->validate = validate;
    self->directory = self->descriptor = -1;
    return self;
}

gboolean
pecm30_speech_media_guard_try_acquire (Pecm30SpeechMediaGuard *self, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (!guard_thread (self, error))
        return FALSE;
    if (self->mode != GUARD_NEW && self->mode != GUARD_WAITING)
        return guard_error (error, G_IO_ERROR_CLOSED, "Media guard is not awaiting acquisition");
    if (!guard_validate (self, &failure) ||
        (self->descriptor < 0 && !guard_open (self, &failure)) || !guard_metadata (self, FALSE, &failure))
        return guard_fail (self, g_steal_pointer (&failure), error);
    if (flock (self->descriptor, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK) {
            if (!guard_metadata (self, FALSE, &failure) || !guard_validate (self, &failure))
                return guard_fail (self, g_steal_pointer (&failure), error);
            self->mode = GUARD_WAITING;
            return guard_error (error, G_IO_ERROR_BUSY, "A cooperating media route writer is still in flight");
        }
        guard_errno (&failure, "Acquire exclusive media route guard");
        return guard_fail (self, g_steal_pointer (&failure), error);
    }
    self->locked = TRUE;
    if (!guard_metadata (self, FALSE, &failure) || !guard_validate (self, &failure))
        return guard_fail (self, g_steal_pointer (&failure), error);
    self->mode = GUARD_HELD;
    self->delivered = TRUE;
    return TRUE;
}

gboolean
pecm30_speech_media_guard_check (Pecm30SpeechMediaGuard *self, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (!guard_thread (self, error))
        return FALSE;
    if (self->mode != GUARD_HELD || !self->locked)
        return guard_error (error, G_IO_ERROR_CLOSED, "Media route guard is not held or is faulted");
    if (!guard_metadata (self, FALSE, &failure) || !guard_validate (self, &failure))
        return guard_fail (self, g_steal_pointer (&failure), error);
    return TRUE;
}

gboolean
pecm30_speech_media_guard_release (Pecm30SpeechMediaGuard *self, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (!guard_thread (self, error))
        return FALSE;
    if (!self->locked || (self->mode != GUARD_HELD && self->mode != GUARD_FAULTED))
        return guard_error (error, G_IO_ERROR_CLOSED, "Media guard has no held lock to release");
    if (flock (self->descriptor, LOCK_UN) < 0)
        guard_errno (&failure, "Release media route guard");
    self->locked = FALSE;
    if (close (self->descriptor) < 0 && !failure)
        guard_errno (&failure, "Close media route guard");
    self->descriptor = -1;
    if (close (self->directory) < 0 && !failure)
        guard_errno (&failure, "Close media guard directory");
    self->directory = -1;
    if (failure)
        return guard_fail (self, g_steal_pointer (&failure), error);
    self->mode = GUARD_RELEASED;
    return TRUE;
}

GVariant *
pecm30_speech_media_guard_snapshot (Pecm30SpeechMediaGuard *self)
{
    const gchar *modes[] = { "new", "waiting", "held", "faulted", "released" };
    GVariantBuilder status;

    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "state", g_variant_new_string (modes[self->mode]));
    g_variant_builder_add (&status, "{sv}", "cooperating-writers-excluded", g_variant_new_boolean (self->locked && self->mode == GUARD_HELD));
    g_variant_builder_add (&status, "{sv}", "fault-history", g_variant_new_boolean (self->failure != NULL));
    g_variant_builder_add (&status, "{sv}", "raw-alsa-clients-excluded", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "modem-channel-released", g_variant_new_boolean (FALSE));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

void
pecm30_speech_media_guard_free (Pecm30SpeechMediaGuard *self)
{
    if (!self)
        return;
    guard_close (self);
    g_weak_ref_clear (&self->owner);
    g_thread_unref (self->thread);
    g_free ((gchar *) self->scope.binding);
    g_clear_error (&self->failure);
    g_free (self);
}

#define _GNU_SOURCE
#include "pecm30-speech-media-latch.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/fs.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define LATCH_LOCK "owner.lock"
#define LATCH_RECORD "blocked"
#define LATCH_NEXT "blocked.next"

struct _Pecm30SpeechMediaLatch {
    int directory, lock;
    gid_t group;
    struct stat directory_identity, lock_identity, record_identity;
    gchar *record, *path;
    gboolean held, owned, interrupted;
};

static gboolean
latch_error (GError **error, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, message);
    return FALSE;
}

static gboolean
latch_errno (GError **error, const gchar *message)
{
    int saved = errno;

    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", message, g_strerror (saved));
    return FALSE;
}

static gboolean
latch_metadata (const struct stat *metadata, gid_t group, gboolean directory)
{
    return metadata->st_uid == 0 && metadata->st_gid == group &&
        (metadata->st_mode & 07777) == (directory ? 02750 : 0640) &&
        (directory ? S_ISDIR (metadata->st_mode) && metadata->st_nlink >= 1 :
         S_ISREG (metadata->st_mode) && metadata->st_nlink == 1);
}

static gboolean
latch_same (const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino &&
        first->st_uid == second->st_uid && first->st_gid == second->st_gid &&
        first->st_mode == second->st_mode && first->st_nlink == second->st_nlink;
}

static gboolean
latch_absent (int directory, const gchar *name, GError **error)
{
    struct stat metadata;

    if (fstatat (directory, name, &metadata, AT_SYMLINK_NOFOLLOW) == 0)
        return latch_error (error, "Speech media is blocked by an existing or interrupted durable latch");
    return errno == ENOENT || latch_errno (error, "Inspect speech media latch absence");
}

static gboolean
latch_identities (Pecm30SpeechMediaLatch *self, GError **error)
{
    struct stat directory, lock, named;

    if (fstat (self->directory, &directory) < 0 || fstat (self->lock, &lock) < 0 ||
        fstatat (self->directory, LATCH_LOCK, &named, AT_SYMLINK_NOFOLLOW) < 0)
        return latch_errno (error, "Inspect durable speech media ownership");
    if (!latch_metadata (&directory, self->group, TRUE) || !latch_same (&directory, &self->directory_identity) ||
        !latch_metadata (&lock, self->group, FALSE) || lock.st_size || !latch_same (&lock, &self->lock_identity) ||
        !latch_same (&lock, &named))
        return latch_error (error, "Speech media directory or ownership lock was replaced or is unsafe");
    if (self->path) {
        struct stat named_directory;
        int descriptor = open (self->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        gboolean same = descriptor >= 0 && fstat (descriptor, &named_directory) == 0 &&
            latch_same (&directory, &named_directory);

        if (descriptor >= 0)
            close (descriptor);
        if (!same)
            return latch_error (error, "Named speech media directory no longer identifies the writer directory");
    }
    return TRUE;
}

static gboolean
latch_open (Pecm30SpeechMediaLatch *self, int directory, gid_t group, GError **error)
{
    struct stat named;

    self->group = group;
    self->directory = fcntl (directory, F_DUPFD_CLOEXEC, 3);
    if (self->directory < 0 || fstat (self->directory, &self->directory_identity) < 0)
        return latch_errno (error, "Open durable speech media directory");
    if (!latch_metadata (&self->directory_identity, group, TRUE))
        return latch_error (error, "Speech media requires a preprovisioned root:audio 2750 directory");
    if (fstatat (self->directory, LATCH_LOCK, &named, AT_SYMLINK_NOFOLLOW) < 0)
        return latch_errno (error, "Inspect preprovisioned speech media lock");
    if (!latch_metadata (&named, group, FALSE) || named.st_size)
        return latch_error (error, "Speech media requires an empty root:audio 0640 single-link ownership lock");
    self->lock = openat (self->directory, LATCH_LOCK, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (self->lock < 0 || fstat (self->lock, &self->lock_identity) < 0)
        return latch_errno (error, "Open durable speech media lock");
    return latch_same (&named, &self->lock_identity) ? latch_identities (self, error) :
        latch_error (error, "Speech media ownership lock changed during open");
}

static gboolean
latch_read_owned (Pecm30SpeechMediaLatch *self, GError **error)
{
    struct stat metadata, named;
    int descriptor;
    gboolean success = FALSE;
    gsize length = strlen (self->record), offset = 0;
    gchar *bytes = NULL;

    descriptor = openat (self->directory, LATCH_RECORD, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0)
        return latch_errno (error, "Read owned durable speech media latch");
    if (fstat (descriptor, &metadata) < 0 ||
        fstatat (self->directory, LATCH_RECORD, &named, AT_SYMLINK_NOFOLLOW) < 0)
        latch_errno (error, "Inspect owned durable speech media latch");
    else if (!latch_metadata (&metadata, self->group, FALSE) || !latch_same (&metadata, &self->record_identity) ||
             !latch_same (&metadata, &named) || metadata.st_size != (off_t) length)
        latch_error (error, "Speech media latch identity or size changed");
    else {
        bytes = g_malloc (length + 1);
        while (offset < length + 1) {
            ssize_t count = read (descriptor, bytes + offset, length + 1 - offset);

            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0) {
                latch_errno (error, "Read complete speech media latch");
                break;
            }
            if (!count) {
                success = offset == length && !memcmp (bytes, self->record, length);
                if (!success)
                    latch_error (error, "Speech media latch bytes changed");
                break;
            }
            offset += count;
        }
        if (offset > length)
            latch_error (error, "Speech media latch grew during readback");
    }
    if (close (descriptor) < 0 && success)
        success = latch_errno (error, "Close speech media latch readback");
    g_free (bytes);
    return success;
}

gboolean
pecm30_speech_media_latch_allowed (int directory, gid_t group, GError **error)
{
    Pecm30SpeechMediaLatch reader = {.directory = -1, .lock = -1};
    gboolean allowed = FALSE;

    if (!latch_open (&reader, directory, group, error))
        goto done;
    if (flock (reader.lock, LOCK_SH | LOCK_NB) < 0) {
        latch_errno (error, "Speech media writer is active");
        goto done;
    }
    allowed = latch_identities (&reader, error) && latch_absent (reader.directory, LATCH_NEXT, error) &&
        latch_absent (reader.directory, LATCH_RECORD, error) && latch_identities (&reader, error);
done:
    if (reader.lock >= 0)
        close (reader.lock);
    if (reader.directory >= 0)
        close (reader.directory);
    return allowed;
}

gboolean
pecm30_speech_media_latch_system_allowed (GError **error)
{
    struct group group, *result = NULL;
    gchar buffer[16384];
    g_auto(GStrv) components = g_strsplit (PECM30_SPEECH_MEDIA_DIRECTORY + 1, "/", -1);
    int directory = -1;
    gboolean allowed = FALSE;
    struct stat metadata;
    int status = getgrnam_r ("audio", &group, buffer, sizeof (buffer), &result);

    if (status || !result)
        return latch_error (error, "Cannot resolve the trusted audio group for the speech media gate");
    directory = open ("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    for (guint index = 0; directory >= 0 && components[index]; index++) {
        int child;

        if (fstat (directory, &metadata) < 0 || metadata.st_uid || (metadata.st_mode & 0022)) {
            latch_error (error, "Unsafe ancestor of the speech media gate directory");
            goto done;
        }
        child = openat (directory, components[index], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        close (directory);
        directory = child;
    }
    if (directory < 0)
        latch_errno (error, "Open system speech media gate directory");
    else
        allowed = pecm30_speech_media_latch_allowed (directory, group.gr_gid, error);
done:
    if (directory >= 0)
        close (directory);
    return allowed;
}

Pecm30SpeechMediaLatch *
pecm30_speech_media_latch_new (int directory, const gchar *path, gid_t group, const gchar *token, GError **error)
{
    Pecm30SpeechMediaLatch *self;

    if (!token || !g_uuid_string_is_valid (token) || !path || !g_path_is_absolute (path)) {
        latch_error (error, "Speech media writer requires an explicit non-sensitive owner UUID");
        return NULL;
    }
    self = g_new0 (Pecm30SpeechMediaLatch, 1);
    self->directory = self->lock = -1;
    self->record = g_strdup_printf ("pecm30-speech-media-v1\nowner=%s\n", token);
    self->path = g_strdup (path);
    if (!latch_open (self, directory, group, error) ||
        !pecm30_speech_media_latch_allowed (self->directory, group, error)) {
        pecm30_speech_media_latch_free (self);
        return NULL;
    }
    return self;
}

gboolean
pecm30_speech_media_latch_check (Pecm30SpeechMediaLatch *self, GError **error)
{
    if (self->interrupted)
        return latch_error (error, "Speech media latch transaction was interrupted; recovery must remain explicit");
    if (!latch_identities (self, error))
        return FALSE;
    if (self->owned)
        return self->held && latch_absent (self->directory, LATCH_NEXT, error) && latch_read_owned (self, error);
    return pecm30_speech_media_latch_allowed (self->directory, self->group, error);
}

gboolean
pecm30_speech_media_latch_block (Pecm30SpeechMediaLatch *self, GError **error)
{
    int descriptor;
    gboolean success = FALSE;
    gsize length = strlen (self->record), offset = 0;

    if (!pecm30_speech_media_latch_check (self, error))
        return FALSE;
    if (self->owned)
        return latch_error (error, "Speech media latch is already owned for this call");
    if (flock (self->lock, LOCK_EX | LOCK_NB) < 0)
        return latch_errno (error, "Acquire speech media writer lock");
    self->held = self->interrupted = TRUE;
    if (!latch_identities (self, error) || !latch_absent (self->directory, LATCH_NEXT, error) ||
        !latch_absent (self->directory, LATCH_RECORD, error))
        return FALSE;
    descriptor = openat (self->directory, LATCH_NEXT, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0640);
    if (descriptor < 0)
        return latch_errno (error, "Create pending durable speech media latch");
    if (fchmod (descriptor, 0640) < 0 || fstat (descriptor, &self->record_identity) < 0)
        latch_errno (error, "Prepare speech media latch metadata");
    else if (!latch_metadata (&self->record_identity, self->group, FALSE))
        latch_error (error, "Speech media latch did not inherit its trusted audio group");
    else {
        while (offset < length) {
            ssize_t count = write (descriptor, self->record + offset, length - offset);

            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                if (!count)
                    errno = EIO;
                latch_errno (error, "Write durable speech media latch");
                break;
            }
            offset += count;
        }
        if (offset == length) {
            success = fsync (descriptor) == 0;
            if (!success)
                latch_errno (error, "Persist speech media latch bytes");
        }
    }
    if (close (descriptor) < 0 && success)
        success = latch_errno (error, "Close pending speech media latch");
    if (!success)
        return FALSE;
    if (!latch_identities (self, error))
        return FALSE;
    if (syscall (SYS_renameat2, self->directory, LATCH_NEXT, self->directory, LATCH_RECORD, RENAME_NOREPLACE) < 0 ||
        fsync (self->directory) < 0)
        return latch_errno (error, "Publish durable speech media latch without replacement");
    if (!latch_absent (self->directory, LATCH_NEXT, error) || !latch_read_owned (self, error))
        return FALSE;
    self->interrupted = FALSE;
    self->owned = TRUE;
    return TRUE;
}

gboolean
pecm30_speech_media_latch_clear (Pecm30SpeechMediaLatch *self, GError **error)
{
    if (!pecm30_speech_media_latch_check (self, error))
        return FALSE;
    if (!self->owned || !self->held)
        return latch_error (error, "Speech media cannot clear an unowned latch");
    self->interrupted = TRUE;
    if (unlinkat (self->directory, LATCH_RECORD, 0) < 0 || fsync (self->directory) < 0)
        return latch_errno (error, "Remove and persist the owned speech media latch after physical cleanup");
    if (!latch_identities (self, error) || !latch_absent (self->directory, LATCH_RECORD, error) ||
        !latch_absent (self->directory, LATCH_NEXT, error))
        return FALSE;
    if (flock (self->lock, LOCK_UN) < 0)
        return latch_errno (error, "Release speech media writer lock");
    self->owned = self->held = self->interrupted = FALSE;
    return TRUE;
}

gboolean
pecm30_speech_media_latch_owned (Pecm30SpeechMediaLatch *self)
{
    return self && (self->owned || self->interrupted);
}

void
pecm30_speech_media_latch_free (Pecm30SpeechMediaLatch *self)
{
    if (!self)
        return;
    if (self->lock >= 0)
        close (self->lock);
    if (self->directory >= 0)
        close (self->directory);
    g_free (self->record);
    g_free (self->path);
    g_free (self);
}

#define _GNU_SOURCE
#include "pecm30-ereg-lease.h"
#include "pecm30-identity.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define EREG_DIRECTORY "pecm30-ereg"
#define EREG_RECORD "lease"
#define EREG_PENDING "lease.next"
#define EREG_LIMIT 1024

struct _Pecm30EregLease {
    int parent;
    int directory;
    int lock;
    gchar *binding;
    gchar *record;
    guint target;
    gboolean removing;
};

static gboolean
lease_error (GError **error, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, message);
    return FALSE;
}

static gboolean
lease_errno (GError **error, const gchar *operation)
{
    int saved = errno;

    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", operation, g_strerror (saved));
    return FALSE;
}

static gchar *
read_small (int descriptor, gsize limit, GError **error)
{
    g_autofree gchar *buffer = g_malloc0 (limit + 2);
    gsize used = 0;

    while (used <= limit) {
        ssize_t count = read (descriptor, buffer + used, limit + 1 - used);

        if (count < 0) {
            if (errno == EINTR)
                continue;
            lease_errno (error, "read bounded EREG input");
            return NULL;
        }
        if (!count)
            break;
        used += count;
    }
    if (used > limit || memchr (buffer, '\0', used) || !g_str_is_ascii (buffer)) {
        lease_error (error, "EREG input is oversized or not canonical ASCII");
        return NULL;
    }
    return g_steal_pointer (&buffer);
}

static gchar *
read_path (const gchar *path, gsize limit, GError **error)
{
    gchar *result;
    int descriptor = open (path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);

    if (descriptor < 0) {
        lease_errno (error, "open EREG identity input");
        return NULL;
    }
    result = read_small (descriptor, limit, error);
    close (descriptor);
    return result;
}

static gboolean
positive_number (const gchar *value, guint64 maximum, guint64 *number)
{
    gchar *end = NULL;
    guint64 parsed;

    if (!value || !value[0] || strlen (value) > 20 || value[0] == '0')
        return FALSE;
    for (const gchar *cursor = value; *cursor; cursor++) {
        if (!g_ascii_isdigit (*cursor))
            return FALSE;
    }
    errno = 0;
    parsed = g_ascii_strtoull (value, &end, 10);
    if (errno || *end || !parsed || parsed > maximum)
        return FALSE;
    *number = parsed;
    return TRUE;
}

gchar *
pecm30_ereg_binding_load (GError **error)
{
    g_autofree gchar *boot = NULL;
    g_autofree gchar *serial = NULL;
    g_autofree gchar *generation = NULL;
    struct stat owner, modem;
    guint64 parsed;

    if (geteuid () != 0) {
        lease_error (error, "EREG lease requires target root");
        return NULL;
    }
    boot = read_path ("/proc/sys/kernel/random/boot_id", 64, error);
    if (!boot)
        return NULL;
    g_strchomp (boot);
    if (!g_uuid_string_is_valid (boot)) {
        lease_error (error, "EREG boot identity invalid");
        return NULL;
    }
    if (!pecm30_identity_get (&serial, error))
        return NULL;
    if (lstat ("/sys/module/pecm30_md_resource_owner", &owner) ||
        lstat ("/sys/module/pecm30_md_loader", &modem)) {
        lease_errno (error, "stat EREG modem incarnation");
        return NULL;
    }
    if (!S_ISDIR (owner.st_mode) || !S_ISDIR (modem.st_mode) || owner.st_uid || modem.st_uid) {
        lease_error (error, "EREG modem incarnation untrusted");
        return NULL;
    }
    generation = read_path ("/sys/module/pecm30_md_resource_owner/parameters/generation", 32, error);
    if (!generation)
        return NULL;
    g_strchomp (generation);
    if (!positive_number (generation, G_MAXUINT64, &parsed)) {
        lease_error (error, "EREG modem generation invalid");
        return NULL;
    }
    return g_strdup_printf ("%s:%s:%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT,
                            boot, serial, (guint64) owner.st_ino, (guint64) modem.st_ino, parsed);
}

static gboolean
secure_stat (int descriptor, gboolean directory, GError **error)
{
    struct stat metadata;

    if (fstat (descriptor, &metadata))
        return lease_errno (error, "stat EREG lease asset");
    if (metadata.st_uid || (metadata.st_mode & 07777) != (directory ? 0700 : 0600) ||
        (directory ? !S_ISDIR (metadata.st_mode) : (!S_ISREG (metadata.st_mode) || metadata.st_nlink != 1)))
        return lease_error (error, "EREG lease asset has unsafe owner/type/mode/link count");
    return TRUE;
}

static gboolean
record_read (Pecm30EregLease *lease, gchar **result, GError **error)
{
    int descriptor = openat (lease->directory, EREG_RECORD, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

    *result = NULL;
    if (descriptor < 0)
        return errno == ENOENT ? TRUE : lease_errno (error, "open EREG lease record");
    if (!secure_stat (descriptor, FALSE, error)) {
        close (descriptor);
        return FALSE;
    }
    *result = read_small (descriptor, EREG_LIMIT, error);
    close (descriptor);
    return *result != NULL;
}

static gboolean
process_start (pid_t pid, guint64 *start, gboolean *zombie, GError **error)
{
    g_autofree gchar *path = g_strdup_printf ("/proc/%ld/stat", (long) pid);
    g_autofree gchar *data = read_path (path, 8192, error);
    g_auto(GStrv) fields = NULL;
    const gchar *end;

    if (!data)
        return FALSE;
    end = strrchr (data, ')');
    if (!end || end[1] != ' ')
        return lease_error (error, "EREG process identity malformed");
    fields = g_strsplit (end + 2, " ", -1);
    if (g_strv_length (fields) < 20 || !positive_number (fields[19], G_MAXUINT64, start))
        return lease_error (error, "EREG process start time malformed");
    *zombie = !g_strcmp0 (fields[0], "Z") || !g_strcmp0 (fields[0], "X");
    return TRUE;
}

static gchar *
make_record (Pecm30EregLease *lease, guint64 pid, guint64 start)
{
    return g_strdup_printf ("PECM30-EREG1\n%s\n%" G_GUINT64_FORMAT "\n%" G_GUINT64_FORMAT "\n0\n%u\n",
                            lease->binding, pid, start, lease->target);
}

static gboolean
record_parse (Pecm30EregLease *lease, GError **error)
{
    g_auto(GStrv) fields = g_strsplit (lease->record, "\n", -1);
    g_autofree gchar *canonical = NULL;
    g_autoptr(GError) probe_error = NULL;
    guint64 pid, start, current_start;
    gboolean zombie;

    if (g_strv_length (fields) != 7 || g_strcmp0 (fields[0], "PECM30-EREG1") ||
        g_strcmp0 (fields[1], lease->binding) || !positive_number (fields[2], G_MAXINT, &pid) ||
        !positive_number (fields[3], G_MAXUINT64, &start))
        return lease_error (error, "EREG lease is malformed or belongs to another boot/target/modem generation");
    canonical = make_record (lease, pid, start);
    if (g_strcmp0 (canonical, lease->record))
        return lease_error (error, "EREG lease original/target or canonical format mismatch");
    if (process_start ((pid_t) pid, &current_start, &zombie, &probe_error)) {
        if (current_start == start && !zombie && pid != (guint64) getpid ())
            return lease_error (error, "EREG lease belongs to another live process");
    } else if (!g_error_matches (probe_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ||
               kill ((pid_t) pid, 0) == 0 || errno != ESRCH)
        return lease_error (error, "EREG prior owner death could not be established");
    return TRUE;
}

void
pecm30_ereg_lease_free (Pecm30EregLease *lease)
{
    if (!lease)
        return;
    if (lease->lock >= 0)
        close (lease->lock);
    if (lease->directory >= 0)
        close (lease->directory);
    if (lease->parent >= 0)
        close (lease->parent);
    g_free (lease->binding);
    g_free (lease->record);
    g_free (lease);
}

static Pecm30EregLease *
lease_open_at (int parent, const gchar *binding, guint target, GError **error)
{
    Pecm30EregLease *lease = g_new0 (Pecm30EregLease, 1);
    struct stat metadata;

    lease->parent = lease->directory = lease->lock = -1;
    lease->target = target;
    lease->binding = g_strdup (binding);
    if (geteuid () || !binding || strlen (binding) > 256 || strchr (binding, '\n') || (target != 5 && target != 9)) {
        lease_error (error, "EREG lease binding/target/root invalid");
        goto failed;
    }
    if (fstat (parent, &metadata) || !S_ISDIR (metadata.st_mode) || metadata.st_uid || (metadata.st_mode & 0022)) {
        lease_error (error, "EREG lease parent directory untrusted");
        goto failed;
    }
    lease->parent = fcntl (parent, F_DUPFD_CLOEXEC, 3);
    if (lease->parent < 0) {
        lease_errno (error, "retain EREG runtime parent");
        goto failed;
    }
    if (mkdirat (parent, EREG_DIRECTORY, 0700) && errno != EEXIST) {
        lease_errno (error, "create EREG private directory");
        goto failed;
    }
    lease->directory = openat (parent, EREG_DIRECTORY, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (lease->directory < 0) {
        lease_errno (error, "open EREG private directory");
        goto failed;
    }
    if (!secure_stat (lease->directory, TRUE, error))
        goto failed;
    lease->lock = openat (lease->directory, "lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (lease->lock < 0) {
        lease_errno (error, "open EREG owner lock");
        goto failed;
    }
    if (!secure_stat (lease->lock, FALSE, error))
        goto failed;
    if (flock (lease->lock, LOCK_EX | LOCK_NB)) {
        lease_errno (error, "lock EREG owner");
        goto failed;
    }
    if (!record_read (lease, &lease->record, error) || (lease->record && !record_parse (lease, error)))
        goto failed;
    return lease;

failed:
    pecm30_ereg_lease_free (lease);
    return NULL;
}

Pecm30EregLease *
pecm30_ereg_lease_open (const gchar *binding, guint target, GError **error)
{
    Pecm30EregLease *lease;
    int parent = open ("/run", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (parent < 0) {
        lease_errno (error, "open EREG runtime parent");
        return NULL;
    }
    lease = lease_open_at (parent, binding, target, error);
    close (parent);
    return lease;
}

gboolean
pecm30_ereg_lease_existing (Pecm30EregLease *lease)
{
    return lease->record != NULL;
}

gboolean
pecm30_ereg_lease_validate (Pecm30EregLease *lease, const gchar *binding, GError **error)
{
    g_autofree gchar *record = NULL;
    struct stat named_directory, directory, named_lock, lock;

    if (g_strcmp0 (binding, lease->binding))
        return lease_error (error, "EREG current boot/target/modem generation changed");
    if (fstat (lease->directory, &directory) || fstat (lease->lock, &lock) ||
        fstatat (lease->parent, EREG_DIRECTORY, &named_directory, AT_SYMLINK_NOFOLLOW) ||
        fstatat (lease->directory, "lock", &named_lock, AT_SYMLINK_NOFOLLOW))
        return lease_errno (error, "revalidate EREG lock/directory location");
    if (directory.st_dev != named_directory.st_dev || directory.st_ino != named_directory.st_ino ||
        lock.st_dev != named_lock.st_dev || lock.st_ino != named_lock.st_ino)
        return lease_error (error, "EREG lock/directory replaced outside its owner");
    if (!secure_stat (lease->directory, TRUE, error) || !secure_stat (lease->lock, FALSE, error) ||
        !record_read (lease, &record, error))
        return FALSE;
    if (g_strcmp0 (record, lease->record))
        return lease_error (error, "EREG lease record changed outside its owner");
    return TRUE;
}

static gboolean
discard_pending (Pecm30EregLease *lease, GError **error)
{
    int descriptor = openat (lease->directory, EREG_PENDING, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    gboolean safe;

    if (descriptor < 0)
        return errno == ENOENT ? TRUE : lease_errno (error, "open EREG abandoned pending record");
    safe = secure_stat (descriptor, FALSE, error);
    close (descriptor);
    if (!safe)
        return FALSE;
    return unlinkat (lease->directory, EREG_PENDING, 0) == 0 ? TRUE : lease_errno (error, "remove EREG abandoned pending record");
}

gboolean
pecm30_ereg_lease_claim (Pecm30EregLease *lease, const gchar *binding, GError **error)
{
    g_autofree gchar *record = NULL;
    guint64 start;
    gboolean zombie;
    gsize offset = 0;
    int descriptor;

    if (lease->removing)
        return lease_error (error, "EREG previous verified removal still needs directory sync");
    if (!pecm30_ereg_lease_validate (lease, binding, error) || !discard_pending (lease, error) ||
        !process_start (getpid (), &start, &zombie, error))
        return FALSE;
    record = make_record (lease, getpid (), start);
    descriptor = openat (lease->directory, EREG_PENDING, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (descriptor < 0)
        return lease_errno (error, "create EREG pending record");
    if (!secure_stat (descriptor, FALSE, error)) {
        close (descriptor);
        return FALSE;
    }
    while (offset < strlen (record)) {
        ssize_t count = write (descriptor, record + offset, strlen (record) - offset);

        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            if (!count)
                errno = EIO;
            lease_errno (error, "write EREG durable record");
            close (descriptor);
            return FALSE;
        }
        offset += count;
    }
    if (fsync (descriptor)) {
        lease_errno (error, "sync EREG pending record");
        close (descriptor);
        return FALSE;
    }
    if (close (descriptor))
        return lease_errno (error, "close EREG pending record");
    if (renameat (lease->directory, EREG_PENDING, lease->directory, EREG_RECORD))
        return lease_errno (error, "publish EREG durable record");
    g_free (lease->record);
    lease->record = g_steal_pointer (&record);
    if (fsync (lease->directory))
        return lease_errno (error, "sync EREG lease publication");
    return TRUE;
}

gboolean
pecm30_ereg_lease_remove (Pecm30EregLease *lease, const gchar *binding, GError **error)
{
    if (!lease->record && !lease->removing)
        return lease_error (error, "EREG owned record absent before release");
    if (!pecm30_ereg_lease_validate (lease, binding, error))
        return FALSE;
    if (!lease->removing) {
        if (unlinkat (lease->directory, EREG_RECORD, 0))
            return lease_errno (error, "remove restored EREG lease");
        g_clear_pointer (&lease->record, g_free);
        lease->removing = TRUE;
    }
    if (fsync (lease->directory))
        return lease_errno (error, "sync EREG restored lease removal");
    lease->removing = FALSE;
    return TRUE;
}

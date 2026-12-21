#define _GNU_SOURCE
#include "pecm30-ims-control-lease.h"
#include "pecm30-identity.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define IMS_CONTROL_DIRECTORY "pecm30-ims-control"
#define IMS_CONTROL_RECORD "lease"
#define IMS_CONTROL_PENDING "lease.next"
#define IMS_CONTROL_LIMIT 1024
#define IMS_CONTROL_ORIGINAL_MAX 2

struct _Pecm30ImsControlLease {
    int parent;
    int directory;
    int lock;
    gchar *binding;
    gchar *record;
    guint target;
    gboolean removing;
    guint original;
    gchar *transaction;
    gboolean busy;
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
            lease_errno (error, "read bounded IMS configuration input");
            return NULL;
        }
        if (!count)
            break;
        used += count;
    }
    if (used > limit || memchr (buffer, '\0', used) || !g_str_is_ascii (buffer)) {
        lease_error (error, "IMS configuration input is oversized or not canonical ASCII");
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
        lease_errno (error, "open IMS configuration identity input");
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
pecm30_ims_control_binding_load (GError **error)
{
    g_autofree gchar *boot = NULL;
    g_autofree gchar *serial = NULL;
    g_autofree gchar *generation = NULL;
    struct stat owner, modem;
    guint64 parsed;

    if (geteuid () != 0) {
        lease_error (error, "IMS configuration lease requires target root");
        return NULL;
    }
    boot = read_path ("/proc/sys/kernel/random/boot_id", 64, error);
    if (!boot)
        return NULL;
    g_strchomp (boot);
    if (!g_uuid_string_is_valid (boot)) {
        lease_error (error, "IMS configuration boot identity invalid");
        return NULL;
    }
    if (!pecm30_identity_get (&serial, error))
        return NULL;
    if (lstat ("/sys/module/pecm30_md_resource_owner", &owner) ||
        lstat ("/sys/module/pecm30_md_loader", &modem)) {
        lease_errno (error, "stat IMS configuration modem incarnation");
        return NULL;
    }
    if (!S_ISDIR (owner.st_mode) || !S_ISDIR (modem.st_mode) || owner.st_uid || modem.st_uid) {
        lease_error (error, "IMS configuration modem incarnation untrusted");
        return NULL;
    }
    generation = read_path ("/sys/module/pecm30_md_resource_owner/parameters/generation", 32, error);
    if (!generation)
        return NULL;
    g_strchomp (generation);
    if (!positive_number (generation, G_MAXUINT64, &parsed)) {
        lease_error (error, "IMS configuration modem generation invalid");
        return NULL;
    }
    {
        g_autofree gchar *exceptions = read_path ("/sys/module/pecm30_md_loader/parameters/md_exceptions", 32, error);
        if (!exceptions)
            return NULL;
        if (g_strcmp0 (g_strchomp (exceptions), "0")) {
            lease_error (error, "IMS configuration cannot operate on an exceptioned modem");
            return NULL;
        }
    }
    return g_strdup_printf ("%s:%s:%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT,
                            boot, serial, (guint64) owner.st_ino, (guint64) modem.st_ino, parsed);
}

static gboolean
secure_stat (int descriptor, gboolean directory, GError **error)
{
    struct stat metadata;

    if (fstat (descriptor, &metadata))
        return lease_errno (error, "stat IMS configuration lease asset");
    if (metadata.st_uid || (metadata.st_mode & 07777) != (directory ? 0700 : 0600) ||
        (directory ? !S_ISDIR (metadata.st_mode) : (!S_ISREG (metadata.st_mode) || metadata.st_nlink != 1)))
        return lease_error (error, "IMS configuration lease asset has unsafe owner/type/mode/link count");
    return TRUE;
}

static gboolean
record_read (Pecm30ImsControlLease *lease, gchar **result, GError **error)
{
    int descriptor = openat (lease->directory, IMS_CONTROL_RECORD, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

    *result = NULL;
    if (descriptor < 0)
        return errno == ENOENT ? TRUE : lease_errno (error, "open IMS configuration lease record");
    if (!secure_stat (descriptor, FALSE, error)) {
        close (descriptor);
        return FALSE;
    }
    *result = read_small (descriptor, IMS_CONTROL_LIMIT, error);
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
        return lease_error (error, "IMS configuration process identity malformed");
    fields = g_strsplit (end + 2, " ", -1);
    if (g_strv_length (fields) < 20 || !positive_number (fields[19], G_MAXUINT64, start))
        return lease_error (error, "IMS configuration process start time malformed");
    *zombie = !g_strcmp0 (fields[0], "Z") || !g_strcmp0 (fields[0], "X");
    return TRUE;
}

static gboolean
canonical_transaction (const gchar *transaction)
{
    if (!transaction || !g_uuid_string_is_valid (transaction))
        return FALSE;
    for (const gchar *cursor = transaction; *cursor; cursor++) {
        if (g_ascii_isupper (*cursor))
            return FALSE;
    }
    return TRUE;
}

gboolean
pecm30_ims_control_lease_prepare (Pecm30ImsControlLease *lease, guint original,
                                 const gchar *transaction, GError **error)
{
    if (lease->record || lease->removing || lease->transaction || original > IMS_CONTROL_ORIGINAL_MAX ||
        !canonical_transaction (transaction))
        return lease_error (error, "IMS configuration metadata requires a fresh lease and canonical transaction/original mode");
    if (!pecm30_ims_control_lease_validate (lease, lease->binding, error))
        return FALSE;
    lease->original = original;
    lease->transaction = g_strdup (transaction);
    return TRUE;
}

gint
pecm30_ims_control_lease_original (Pecm30ImsControlLease *lease)
{
    return lease->transaction ? (gint) lease->original : -1;
}

const gchar *
pecm30_ims_control_lease_transaction (Pecm30ImsControlLease *lease)
{
    return lease->transaction;
}

gboolean
pecm30_ims_control_lease_busy (Pecm30ImsControlLease *lease)
{
    return !lease->transaction || lease->busy;
}

gboolean
pecm30_ims_control_lease_mark_busy (Pecm30ImsControlLease *lease, const gchar *binding,
                                   gboolean busy, GError **error)
{
    if (!lease->transaction || !lease->record || !pecm30_ims_control_lease_validate (lease, binding, error)) {
        if (!error || !*error)
            lease_error (error, "IMS configuration command boundary needs an owned v2 intent");
        return FALSE;
    }
    lease->busy = !!busy;
    return pecm30_ims_control_lease_claim (lease, binding, error);
}

static gchar *
make_record (Pecm30ImsControlLease *lease, guint64 pid, guint64 start)
{
    if (lease->transaction)
        return g_strdup_printf ("PECM30-IMS-CONTROL2\n%s\n%" G_GUINT64_FORMAT "\n%" G_GUINT64_FORMAT "\n%u\n%u\n%s\n%u\n",
                                lease->binding, pid, start, lease->original, lease->target, lease->transaction, lease->busy);
    return g_strdup_printf ("PECM30-IMS-CONTROL1\n%s\n%" G_GUINT64_FORMAT "\n%" G_GUINT64_FORMAT "\n0\n%u\n",
                            lease->binding, pid, start, lease->target);
}

static gboolean
record_parse (Pecm30ImsControlLease *lease, GError **error)
{
    g_auto(GStrv) fields = g_strsplit (lease->record, "\n", -1);
    g_autofree gchar *canonical = NULL;
    g_autoptr(GError) probe_error = NULL;
    guint64 pid, start, current_start;
    gboolean zombie;
    guint count = g_strv_length (fields);

    if ((count != 7 && count != 9) || g_strcmp0 (fields[1], lease->binding) ||
        !positive_number (fields[2], G_MAXINT, &pid) || !positive_number (fields[3], G_MAXUINT64, &start))
        return lease_error (error, "IMS configuration lease is malformed or belongs to another boot/target/modem generation");
    if (count == 9) {
        if (g_strcmp0 (fields[0], "PECM30-IMS-CONTROL2") || strlen (fields[4]) != 1 ||
            fields[4][0] < '0' || fields[4][0] > '0' + IMS_CONTROL_ORIGINAL_MAX || !canonical_transaction (fields[6]) ||
            (g_strcmp0 (fields[7], "0") && g_strcmp0 (fields[7], "1")))
            return lease_error (error, "IMS configuration recovery metadata is invalid");
        lease->original = fields[4][0] - '0';
        lease->transaction = g_strdup (fields[6]);
        lease->busy = !g_strcmp0 (fields[7], "1");
    } else if (g_strcmp0 (fields[0], "PECM30-IMS-CONTROL1"))
        return lease_error (error, "IMS configuration lease format is unsupported");
    canonical = make_record (lease, pid, start);
    if (g_strcmp0 (canonical, lease->record))
        return lease_error (error, "IMS configuration lease original/target or canonical format mismatch");
    if (process_start ((pid_t) pid, &current_start, &zombie, &probe_error)) {
        if (current_start == start && !zombie && pid != (guint64) getpid ())
            return lease_error (error, "IMS configuration lease belongs to another live process");
    } else if (!g_error_matches (probe_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ||
               kill ((pid_t) pid, 0) == 0 || errno != ESRCH)
        return lease_error (error, "IMS configuration prior owner death could not be established");
    return TRUE;
}


void
pecm30_ims_control_lease_free (Pecm30ImsControlLease *lease)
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
    g_free (lease->transaction);
    g_free (lease->record);
    g_free (lease);
}

static Pecm30ImsControlLease *
lease_open_at (int parent, const gchar *binding, guint target, GError **error)
{
    Pecm30ImsControlLease *lease = g_new0 (Pecm30ImsControlLease, 1);
    struct stat metadata;

    lease->parent = lease->directory = lease->lock = -1;
    lease->target = target;
    lease->binding = g_strdup (binding);
    if (geteuid () || !binding || strlen (binding) > 256 || strchr (binding, '\n') || (target != 1)) {
        lease_error (error, "IMS configuration lease binding/target/root invalid");
        goto failed;
    }
    if (fstat (parent, &metadata) || !S_ISDIR (metadata.st_mode) || metadata.st_uid || (metadata.st_mode & 0022)) {
        lease_error (error, "IMS configuration lease parent directory untrusted");
        goto failed;
    }
    lease->parent = fcntl (parent, F_DUPFD_CLOEXEC, 3);
    if (lease->parent < 0) {
        lease_errno (error, "retain IMS configuration runtime parent");
        goto failed;
    }
    if (mkdirat (parent, IMS_CONTROL_DIRECTORY, 0700) && errno != EEXIST) {
        lease_errno (error, "create IMS configuration private directory");
        goto failed;
    }
    lease->directory = openat (parent, IMS_CONTROL_DIRECTORY, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (lease->directory < 0) {
        lease_errno (error, "open IMS configuration private directory");
        goto failed;
    }
    if (!secure_stat (lease->directory, TRUE, error))
        goto failed;
    lease->lock = openat (lease->directory, "lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (lease->lock < 0) {
        lease_errno (error, "open IMS configuration owner lock");
        goto failed;
    }
    if (!secure_stat (lease->lock, FALSE, error))
        goto failed;
    if (flock (lease->lock, LOCK_EX | LOCK_NB)) {
        lease_errno (error, "lock IMS configuration owner");
        goto failed;
    }
    if (!record_read (lease, &lease->record, error) || (lease->record && !record_parse (lease, error)))
        goto failed;
    return lease;

failed:
    pecm30_ims_control_lease_free (lease);
    return NULL;
}

Pecm30ImsControlLease *
pecm30_ims_control_lease_open (const gchar *binding, guint target, GError **error)
{
    Pecm30ImsControlLease *lease;
    int parent = open ("/run", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (parent < 0) {
        lease_errno (error, "open IMS configuration runtime parent");
        return NULL;
    }
    lease = lease_open_at (parent, binding, target, error);
    close (parent);
    return lease;
}

gboolean
pecm30_ims_control_lease_existing (Pecm30ImsControlLease *lease)
{
    return lease->record != NULL;
}

gboolean
pecm30_ims_control_lease_validate (Pecm30ImsControlLease *lease, const gchar *binding, GError **error)
{
    g_autofree gchar *record = NULL;
    struct stat named_directory, directory, named_lock, lock;

    if (g_strcmp0 (binding, lease->binding))
        return lease_error (error, "IMS configuration current boot/target/modem generation changed");
    if (fstat (lease->directory, &directory) || fstat (lease->lock, &lock) ||
        fstatat (lease->parent, IMS_CONTROL_DIRECTORY, &named_directory, AT_SYMLINK_NOFOLLOW) ||
        fstatat (lease->directory, "lock", &named_lock, AT_SYMLINK_NOFOLLOW))
        return lease_errno (error, "revalidate IMS configuration lock/directory location");
    if (directory.st_dev != named_directory.st_dev || directory.st_ino != named_directory.st_ino ||
        lock.st_dev != named_lock.st_dev || lock.st_ino != named_lock.st_ino)
        return lease_error (error, "IMS configuration lock/directory replaced outside its owner");
    if (!secure_stat (lease->directory, TRUE, error) || !secure_stat (lease->lock, FALSE, error) ||
        !record_read (lease, &record, error))
        return FALSE;
    if (g_strcmp0 (record, lease->record))
        return lease_error (error, "IMS configuration lease record changed outside its owner");
    return TRUE;
}

static gboolean
discard_pending (Pecm30ImsControlLease *lease, GError **error)
{
    int descriptor = openat (lease->directory, IMS_CONTROL_PENDING, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    gboolean safe;

    if (descriptor < 0)
        return errno == ENOENT ? TRUE : lease_errno (error, "open IMS configuration abandoned pending record");
    safe = secure_stat (descriptor, FALSE, error);
    close (descriptor);
    if (!safe)
        return FALSE;
    return unlinkat (lease->directory, IMS_CONTROL_PENDING, 0) == 0 ? TRUE : lease_errno (error, "remove IMS configuration abandoned pending record");
}

gboolean
pecm30_ims_control_lease_claim (Pecm30ImsControlLease *lease, const gchar *binding, GError **error)
{
    g_autofree gchar *record = NULL;
    guint64 start;
    gboolean zombie;
    gsize offset = 0;
    int descriptor;

    if (lease->removing)
        return lease_error (error, "IMS configuration previous verified removal still needs directory sync");
    if (!pecm30_ims_control_lease_validate (lease, binding, error) || !discard_pending (lease, error) ||
        !process_start (getpid (), &start, &zombie, error))
        return FALSE;
    record = make_record (lease, getpid (), start);
    descriptor = openat (lease->directory, IMS_CONTROL_PENDING, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (descriptor < 0)
        return lease_errno (error, "create IMS configuration pending record");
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
            lease_errno (error, "write IMS configuration durable record");
            close (descriptor);
            return FALSE;
        }
        offset += count;
    }
    if (fsync (descriptor)) {
        lease_errno (error, "sync IMS configuration pending record");
        close (descriptor);
        return FALSE;
    }
    if (close (descriptor))
        return lease_errno (error, "close IMS configuration pending record");
    if (renameat (lease->directory, IMS_CONTROL_PENDING, lease->directory, IMS_CONTROL_RECORD))
        return lease_errno (error, "publish IMS configuration durable record");
    g_free (lease->record);
    lease->record = g_steal_pointer (&record);
    if (fsync (lease->directory))
        return lease_errno (error, "sync IMS configuration lease publication");
    return TRUE;
}

gboolean
pecm30_ims_control_lease_remove (Pecm30ImsControlLease *lease, const gchar *binding, GError **error)
{
    if (lease->transaction && lease->busy)
        return lease_error (error, "IMS configuration command boundary is uncertain; intent must remain");
    if (!lease->record && !lease->removing)
        return lease_error (error, "IMS configuration owned record absent before release");
    if (!pecm30_ims_control_lease_validate (lease, binding, error))
        return FALSE;
    if (!lease->removing) {
        if (unlinkat (lease->directory, IMS_CONTROL_RECORD, 0))
            return lease_errno (error, "remove restored IMS configuration lease");
        g_clear_pointer (&lease->record, g_free);
        lease->removing = TRUE;
    }
    if (fsync (lease->directory))
        return lease_errno (error, "sync IMS configuration restored lease removal");
    lease->removing = FALSE;
    return TRUE;
}

static gboolean
intent_pending_at (int parent, GError **error)
{
    struct stat metadata;
    int directory = openat (parent, IMS_CONTROL_DIRECTORY, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    gboolean pending;

    if (directory < 0) {
        if (errno == ENOENT)
            return FALSE;
        lease_errno (error, "inspect IMS configuration intent directory");
        return TRUE;
    }
    if (!secure_stat (directory, TRUE, error)) {
        close (directory);
        return TRUE;
    }
    pending = fstatat (directory, IMS_CONTROL_RECORD, &metadata, AT_SYMLINK_NOFOLLOW) == 0;
    if (!pending && errno != ENOENT) {
        lease_errno (error, "inspect IMS configuration intent record");
        pending = TRUE;
    }
    close (directory);
    return pending;
}

gboolean
pecm30_ims_control_intent_pending (GError **error)
{
    int parent = open ("/run", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    gboolean pending;

    if (parent < 0) {
        lease_errno (error, "inspect IMS runtime parent");
        return TRUE;
    }
    pending = intent_pending_at (parent, error);
    close (parent);
    return pending;
}

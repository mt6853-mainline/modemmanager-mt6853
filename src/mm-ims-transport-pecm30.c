#include <config.h>
#include "mm-ims-transport-pecm30.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "pecm30-identity.h"

static const gchar *anchor_ports[] = {
    "/dev/ttyCCCI0", "/dev/gsmtty1", "/dev/gsmtty2", "/dev/gsmtty3", "/dev/gsmtty5",
    "/dev/gsmtty59", "/dev/gsmtty45", "/dev/gsmtty44", "/dev/gsmtty58"
};

static gboolean
transport_error (GError **error, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, message);
    return FALSE;
}

static gboolean
transport_process_matches (const gchar *process, const gchar *pid, const gchar *starttime)
{
    g_autofree gchar *stat_path = g_build_filename (process, "stat", NULL);
    g_autofree gchar *content = NULL;
    g_autofree gchar *prefix = g_strconcat (pid, " (", NULL);
    g_auto(GStrv) fields = NULL;
    struct stat metadata;
    gchar *end;

    if (lstat (process, &metadata) || !S_ISDIR (metadata.st_mode) || metadata.st_uid != geteuid () ||
        !g_file_get_contents (stat_path, &content, NULL, NULL) || !g_str_has_prefix (content, prefix))
        return FALSE;
    end = strrchr (content, ')');
    if (!end || end[1] != ' ')
        return FALSE;
    fields = g_strsplit (end + 2, " ", -1);
    return g_strv_length (fields) >= 20 && fields[0][0] && !strchr ("ZX", fields[0][0]) &&
           g_str_equal (fields[19], starttime);
}

static gboolean
transport_check_at (const gchar *runtime, const gchar *proc, GError **error)
{
    g_autofree gchar *serial = NULL;
    g_autofree gchar *escaped_serial = NULL;
    g_autofree gchar *pattern = NULL;
    g_autoptr(GRegex) regex = NULL;
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *pid = NULL;
    g_autofree gchar *starttime = NULL;
    g_autofree gchar *process = NULL;
    g_autofree gchar *descriptors = NULL;
    g_autoptr(GDir) directory = NULL;
    struct stat metadata;
    gchar record[2048];
    guint seen[G_N_ELEMENTS (anchor_ports)] = { 0 };
    int parent;
    int descriptor;
    ssize_t length;
    const gchar *entry;

    if (!pecm30_identity_get (&serial, error))
        return FALSE;
    escaped_serial = pecm30_identity_regex_escape (serial);
    pattern = g_strdup_printf (
        "\\A\\{\"serial\": \"%s\", \"pid\": ([1-9][0-9]{0,9}), \"starttime\": \"([1-9][0-9]{0,19})\", "
        "\"base\": 0, \"ports\": \\[\"gsmtty1\", \"gsmtty2\", \"gsmtty3\", \"gsmtty5\", "
        "\"gsmtty59\", \"gsmtty45\", \"gsmtty44\", \"gsmtty58\"\\], "
        "\"physical\": \"/dev/ttyCCCI0\", \"pdp_activated\": false, \"ims_anchor\": \"cold-before-probe-v1\"\\}\\z",
        escaped_serial);
    regex = g_regex_new (pattern, G_REGEX_RAW, 0, NULL);

    parent = open (runtime, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0)
        return transport_error (error, "IMS requires a protected cold-attach MUX anchor directory");
    if (fstat (parent, &metadata) || metadata.st_uid != geteuid () || metadata.st_mode & 0077) {
        close (parent);
        return transport_error (error, "IMS MUX anchor directory is not private to its owner");
    }
    descriptor = openat (parent, "ready.json", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    close (parent);
    if (descriptor < 0)
        return transport_error (error, "IMS cold-attach anchor record is missing or unsafe");
    if (fstat (descriptor, &metadata) || !S_ISREG (metadata.st_mode) || metadata.st_uid != geteuid () ||
        metadata.st_mode & 0077 || metadata.st_nlink != 1 || metadata.st_size <= 0 || (guint64) metadata.st_size >= sizeof (record)) {
        close (descriptor);
        return transport_error (error, "IMS cold-attach anchor record failed metadata validation");
    }
    do {
        length = read (descriptor, record, sizeof (record) - 1);
    } while (length < 0 && errno == EINTR);
    close (descriptor);
    if (length != metadata.st_size || memchr (record, '\0', MAX (length, 0)))
        return transport_error (error, "IMS cold-attach anchor record was incomplete or changed");
    record[length] = '\0';
    if (!regex || !g_regex_match (regex, record, 0, &match))
        return transport_error (error, "DLCI58 must be held raw from cold MUX attachment before MM probing; a late fd is not sufficient");
    pid = g_match_info_fetch (match, 1);
    starttime = g_match_info_fetch (match, 2);
    process = g_build_filename (proc, pid, NULL);
    if (!transport_process_matches (process, pid, starttime))
        return transport_error (error, "IMS cold-attach MUX process identity is no longer valid");
    descriptors = g_build_filename (process, "fd", NULL);
    directory = g_dir_open (descriptors, 0, NULL);
    if (!directory)
        return transport_error (error, "IMS cannot inspect the original MUX anchor descriptors");
    while ((entry = g_dir_read_name (directory))) {
        g_autofree gchar *path = g_build_filename (descriptors, entry, NULL);
        g_autoptr(GError) link_error = NULL;
        g_autofree gchar *target = g_file_read_link (path, &link_error);

        if (!target) {
            if (g_error_matches (link_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
                continue;
            g_set_error (error, G_IO_ERROR,
                         g_error_matches (link_error, G_FILE_ERROR, G_FILE_ERROR_ACCES) ||
                         g_error_matches (link_error, G_FILE_ERROR, G_FILE_ERROR_PERM) ?
                         G_IO_ERROR_PERMISSION_DENIED : G_IO_ERROR_FAILED,
                         "Cannot inspect IMS MUX anchor descriptor %s: %s", path,
                         link_error ? link_error->message : "missing readlink result");
            return FALSE;
        }

        for (guint index = 0; target && index < G_N_ELEMENTS (anchor_ports); index++)
            if (g_str_equal (target, anchor_ports[index]))
                seen[index]++;
    }
    for (guint index = 0; index < G_N_ELEMENTS (anchor_ports); index++)
        if (seen[index] != 1)
            return transport_error (error, "IMS cold-attach MUX no longer holds exactly one original anchor for every required channel");
    if (!transport_process_matches (process, pid, starttime))
        return transport_error (error, "IMS MUX anchor process changed during inspection");
    return TRUE;
}

gboolean
pecm30_ims_transport_ready (GError **error)
{
    return transport_check_at ("/run/pecm30-gsm-mux", "/proc", error);
}

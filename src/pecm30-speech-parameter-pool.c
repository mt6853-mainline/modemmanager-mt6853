#include "pecm30-speech-parameter-pool.h"
#include "pecm30-speech-usip-core.h"
#include "pecm30-identity.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    Pecm30SpeechParameterIdentity identity;
    gchar *filename;
    GBytes *bytes;
} ParameterEntry;

struct _Pecm30SpeechParameterPool {
    GObject parent;
    int directory;
    GThread *thread;
    gchar *catalog_sha256;
    gchar *source_sha256;
    ParameterEntry entries[28];
};

G_DEFINE_TYPE (Pecm30SpeechParameterPool, pecm30_speech_parameter_pool, G_TYPE_OBJECT)

static const struct {
    const gchar *profile;
    const gchar *slug;
    guint32 input;
    guint32 output;
} parameter_profiles[] = {
    {"Normal", "normal", 0x80000004, 1}, {"Handsfree", "handsfree", 0x80000004, 2},
    {"4_pole_Headset", "4_pole_headset", 0x80000010, 4}, {"3_pole_Headset", "3_pole_headset", 0x80000004, 8},
};

static gboolean
pool_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static gboolean
pool_errno (GError **error, const gchar *operation)
{
    int saved = errno;

    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", operation, g_strerror (saved));
    return FALSE;
}

static gboolean
sha_valid (const gchar *value)
{
    if (!value || strlen (value) != 64)
        return FALSE;
    for (guint index = 0; index < 64; index++)
        if (!(g_ascii_isdigit (value[index]) || (value[index] >= 'a' && value[index] <= 'f')))
            return FALSE;
    return TRUE;
}

static gboolean
directory_safe (int descriptor, GError **error)
{
    struct stat metadata;

    if (fstat (descriptor, &metadata) < 0)
        return pool_errno (error, "Inspect pinned speech directory");
    if (!S_ISDIR (metadata.st_mode) || metadata.st_uid != 0 || (metadata.st_mode & 0022))
        return pool_error (error, G_IO_ERROR_PERMISSION_DENIED, "Speech pool requires a root-owned, non-shared-writable directory fd");
    return TRUE;
}

static GBytes *
read_verified (int directory, const gchar *name, gsize maximum, const gchar *sha256, GError **error)
{
    int descriptor;
    struct stat before, after;
    g_autofree guint8 *buffer = NULL;
    g_autofree gchar *actual = NULL;
    gsize consumed = 0;
    gboolean success = FALSE;

    if (!directory_safe (directory, error))
        return NULL;
    descriptor = openat (directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0) {
        pool_errno (error, "Open pinned speech file");
        return NULL;
    }
    if (fstat (descriptor, &before) < 0) {
        pool_errno (error, "Inspect pinned speech file");
        goto finished;
    }
    if (!S_ISREG (before.st_mode) || before.st_uid != 0 || before.st_nlink != 1 ||
        (before.st_mode & 0022) || before.st_size <= 0 || (guint64) before.st_size > maximum) {
        pool_error (error, G_IO_ERROR_PERMISSION_DENIED, "Speech file has unsafe identity, permissions, type or bounded size");
        goto finished;
    }
    buffer = g_malloc ((gsize) before.st_size);
    while (consumed < (gsize) before.st_size) {
        ssize_t count = read (descriptor, buffer + consumed, (gsize) before.st_size - consumed);

        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            pool_errno (error, "Read pinned speech file");
            goto finished;
        }
        if (!count) {
            pool_error (error, G_IO_ERROR_PARTIAL_INPUT, "Pinned speech file shortened while reading");
            goto finished;
        }
        consumed += (gsize) count;
    }
    if (fstat (descriptor, &after) < 0) {
        pool_errno (error, "Recheck pinned speech file");
        goto finished;
    }
    if (before.st_dev != after.st_dev || before.st_ino != after.st_ino || before.st_size != after.st_size ||
        before.st_mode != after.st_mode || before.st_uid != after.st_uid || before.st_gid != after.st_gid ||
        before.st_nlink != after.st_nlink || before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec || before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec != after.st_ctim.tv_nsec || !directory_safe (directory, error)) {
        if (!error || !*error)
            pool_error (error, G_IO_ERROR_BUSY, "Speech file identity or metadata changed while reading");
        goto finished;
    }
    actual = g_compute_checksum_for_data (G_CHECKSUM_SHA256, buffer, consumed);
    if (g_strcmp0 (actual, sha256)) {
        pool_error (error, G_IO_ERROR_INVALID_DATA, "Speech file does not match the external catalog/blob SHA256");
        goto finished;
    }
    success = TRUE;
finished:
    close (descriptor);
    return success ? g_bytes_new_take (g_steal_pointer (&buffer), consumed) : NULL;
}

static gboolean
key_uint (GKeyFile *catalog, const gchar *group, const gchar *key, guint64 expected, GError **error)
{
    g_autoptr(GError) failure = NULL;
    guint64 observed = g_key_file_get_uint64 (catalog, group, key, &failure);

    if (failure) {
        g_propagate_error (error, g_steal_pointer (&failure));
        return FALSE;
    }
    return observed == expected || pool_error (error, G_IO_ERROR_INVALID_DATA, "Speech catalog integer does not match the supported identity");
}

static gboolean
key_text (GKeyFile *catalog, const gchar *group, const gchar *key, const gchar *expected, GError **error)
{
    g_autofree gchar *observed = g_key_file_get_string (catalog, group, key, error);

    if (!observed)
        return FALSE;
    return !g_strcmp0 (observed, expected) || pool_error (error, G_IO_ERROR_INVALID_DATA, "Speech catalog text does not match the supported provenance");
}

static gboolean
key_count (GKeyFile *catalog, const gchar *group, gsize expected, GError **error)
{
    gsize count = 0;
    g_auto(GStrv) keys = g_key_file_get_keys (catalog, group, &count, error);

    if (!keys)
        return FALSE;
    return count == expected || pool_error (error, G_IO_ERROR_INVALID_DATA, "Speech catalog group has extra, duplicate or missing keys");
}

Pecm30SpeechParameterPool *
pecm30_speech_parameter_pool_new_from_fd (int directory, const gchar *catalog_sha256, GError **error)
{
    g_autoptr(Pecm30SpeechParameterPool) self = NULL;
    g_autoptr(GBytes) bytes = NULL;
    g_autoptr(GKeyFile) catalog = g_key_file_new ();
    g_auto(GStrv) groups = NULL;
    g_autofree gchar *serial = NULL;
    gsize length, group_count;
    gconstpointer data;

    if (!sha_valid (catalog_sha256)) {
        pool_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech catalog requires an externally pinned SHA256");
        return NULL;
    }
    self = g_object_new (PECM30_TYPE_SPEECH_PARAMETER_POOL, NULL);
    self->directory = fcntl (directory, F_DUPFD_CLOEXEC, 3);
    if (self->directory < 0) {
        pool_errno (error, "Retain speech pool directory fd");
        return NULL;
    }
    bytes = read_verified (self->directory, "catalog.ini", 65536, catalog_sha256, error);
    if (!bytes)
        return NULL;
    data = g_bytes_get_data (bytes, &length);
    if (!g_key_file_load_from_data (catalog, data, length, G_KEY_FILE_NONE, error))
        return NULL;
    if (!pecm30_identity_get (&serial, error))
        return NULL;
    groups = g_key_file_get_groups (catalog, &group_count);
    if (group_count != 29 || !key_count (catalog, "package", 9, error) ||
        !key_uint (catalog, "package", "version", 1, error) ||
        !key_uint (catalog, "package", "parameter-bytes", PECM30_SPEECH_USIP_BLOB_SIZE, error) ||
        !key_uint (catalog, "package", "profile-count", 28, error) ||
        !key_uint (catalog, "package", "modem-version", 0x3000, error) ||
        !key_text (catalog, "package", "serial", serial, error) ||
        !key_text (catalog, "package", "scope", "vendor-default-xml-only", error) ||
        !key_text (catalog, "package", "transport", "usip", error) ||
        !key_text (catalog, "package", "runtime-overrides-collected", "false", error)) {
        if (!error || !*error)
            pool_error (error, G_IO_ERROR_INVALID_DATA, "Unsupported speech catalog shape");
        return NULL;
    }
    self->source_sha256 = g_key_file_get_string (catalog, "package", "source-package-sha256", error);
    if (!sha_valid (self->source_sha256)) {
        if (!error || !*error)
            pool_error (error, G_IO_ERROR_INVALID_DATA, "Invalid speech source package identity");
        return NULL;
    }
    self->catalog_sha256 = g_strdup (catalog_sha256);
    for (guint profile = 0; profile < G_N_ELEMENTS (parameter_profiles); profile++) {
        for (guint volume = 0; volume < 7; volume++) {
            ParameterEntry *entry = &self->entries[profile * 7 + volume];
            g_autofree gchar *group = g_strdup_printf ("device%u-volume%u", parameter_profiles[profile].output, volume);
            g_autofree gchar *filename = g_strdup_printf ("%s-volume%u.bin", parameter_profiles[profile].slug, volume);
            g_autofree gchar *sha256 = NULL;

            if (!key_count (catalog, group, 7, error) ||
                !key_text (catalog, group, "profile", parameter_profiles[profile].profile, error) ||
                !key_text (catalog, group, "file", filename, error) ||
                !key_uint (catalog, group, "volume", volume, error) ||
                !key_uint (catalog, group, "input-device", parameter_profiles[profile].input, error) ||
                !key_uint (catalog, group, "output-device", parameter_profiles[profile].output, error) ||
                !key_uint (catalog, group, "feature-mask", 0, error))
                return NULL;
            sha256 = g_key_file_get_string (catalog, group, "sha256", error);
            if (!sha_valid (sha256)) {
                if (!error || !*error)
                    pool_error (error, G_IO_ERROR_INVALID_DATA, "Invalid speech blob identity");
                return NULL;
            }
            entry->filename = g_strdup (filename);
            entry->identity.input_device = parameter_profiles[profile].input;
            entry->identity.output_device = parameter_profiles[profile].output;
            entry->identity.volume = volume;
            g_strlcpy (entry->identity.profile, parameter_profiles[profile].profile, sizeof (entry->identity.profile));
            g_strlcpy (entry->identity.sha256, sha256, sizeof (entry->identity.sha256));
        }
    }
    return g_steal_pointer (&self);
}

static guint16
blob_short (const guint8 *blob, guint offset)
{
    return (guint16) blob[offset] | (guint16) ((guint16) blob[offset + 1] << 8);
}

gboolean
pecm30_speech_parameter_pool_select (Pecm30SpeechParameterPool *self, guint32 output_device, guint volume,
                                    GBytes **parameters, Pecm30SpeechParameterIdentity *identity, GError **error)
{
    if (self->thread != g_thread_self () || self->directory < 0)
        return pool_error (error, G_IO_ERROR_CLOSED, "Speech parameter pool is disposed or belongs to another thread");
    if (!parameters || !identity || volume > 6)
        return pool_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech profile requires an explicit physical device and volume index");
    for (guint profile = 0; profile < G_N_ELEMENTS (parameter_profiles); profile++) {
        ParameterEntry *entry = &self->entries[profile * 7 + volume];

        if (parameter_profiles[profile].output != output_device)
            continue;
        if (!entry->bytes) {
            g_autoptr(GBytes) bytes = read_verified (self->directory, entry->filename, PECM30_SPEECH_USIP_BLOB_SIZE,
                                                   entry->identity.sha256, error);
            const guint8 *blob;
            gsize length;

            if (!bytes)
                return FALSE;
            blob = g_bytes_get_data (bytes, &length);
            if (length != PECM30_SPEECH_USIP_BLOB_SIZE || blob_short (blob, 3072) != 1 ||
                blob_short (blob, 3074) != 11 || blob_short (blob, 3076) != 0x1010 || blob_short (blob, 3078) ||
                blob_short (blob, 3082) || blob_short (blob, 3084) != output_device || blob_short (blob, 3086) != volume ||
                blob_short (blob, 3088) != 12 || blob_short (blob, 3114) != 16 || blob_short (blob, 3208) != 0x0b0b)
                return pool_error (error, G_IO_ERROR_INVALID_DATA, "Pinned speech blob has a different layout, physical profile or volume");
            entry->bytes = g_steal_pointer (&bytes);
        }
        *parameters = g_bytes_ref (entry->bytes);
        *identity = entry->identity;
        return TRUE;
    }
    return pool_error (error, G_IO_ERROR_NOT_SUPPORTED, "Only the four pinned physical speech profiles are supported");
}

GVariant *
pecm30_speech_parameter_pool_snapshot (Pecm30SpeechParameterPool *self)
{
    GVariantBuilder status;
    guint loaded = 0;

    for (guint index = 0; index < G_N_ELEMENTS (self->entries); index++)
        loaded += self->entries[index].bytes != NULL;
    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "catalog-sha256", g_variant_new_string (self->catalog_sha256 ? self->catalog_sha256 : ""));
    g_variant_builder_add (&status, "{sv}", "source-package-sha256", g_variant_new_string (self->source_sha256 ? self->source_sha256 : ""));
    g_variant_builder_add (&status, "{sv}", "loaded-profiles", g_variant_new_uint32 (loaded));
    g_variant_builder_add (&status, "{sv}", "scope", g_variant_new_string ("vendor-default-xml-only"));
    g_variant_builder_add (&status, "{sv}", "runtime-calibrated", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "modem-acceptance-proven", g_variant_new_boolean (FALSE));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

static void
pecm30_speech_parameter_pool_dispose (GObject *object)
{
    Pecm30SpeechParameterPool *self = PECM30_SPEECH_PARAMETER_POOL (object);

    if (self->directory >= 0) {
        close (self->directory);
        self->directory = -1;
    }
    G_OBJECT_CLASS (pecm30_speech_parameter_pool_parent_class)->dispose (object);
}

static void
pecm30_speech_parameter_pool_finalize (GObject *object)
{
    Pecm30SpeechParameterPool *self = PECM30_SPEECH_PARAMETER_POOL (object);

    for (guint index = 0; index < G_N_ELEMENTS (self->entries); index++) {
        g_free (self->entries[index].filename);
        g_clear_pointer (&self->entries[index].bytes, g_bytes_unref);
    }
    g_thread_unref (self->thread);
    g_free (self->catalog_sha256);
    g_free (self->source_sha256);
    G_OBJECT_CLASS (pecm30_speech_parameter_pool_parent_class)->finalize (object);
}

static void
pecm30_speech_parameter_pool_class_init (Pecm30SpeechParameterPoolClass *klass)
{
    G_OBJECT_CLASS (klass)->dispose = pecm30_speech_parameter_pool_dispose;
    G_OBJECT_CLASS (klass)->finalize = pecm30_speech_parameter_pool_finalize;
}

static void
pecm30_speech_parameter_pool_init (Pecm30SpeechParameterPool *self)
{
    self->directory = -1;
    self->thread = g_thread_ref (g_thread_self ());
}

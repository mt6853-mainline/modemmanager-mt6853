#define _GNU_SOURCE
#include "pecm30-speech-platform.h"
#include "pecm30-speech-media-protocol.h"
#include "pecm30-identity.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static const gchar *nv_names[] = {"nvram", "nvdata", "nvcfg", "protect1", "protect2"};
static const guint64 nv_sizes[] = {67108864, 67108864, 33554432, 8388608, 8388608};

struct _Pecm30SpeechPlatform {
    GObject parent;
    GThread *thread;
    Pecm30SpeechBindingLoad load_binding;
    Pecm30SpeechScope scope;
    Pecm30SpeechBackend *backend;
    gboolean enabled, retired, claim_on_bind, follow_jack;
    guint configured_rate, configured_output, configured_volume;
    int nv[5], loader, owner;
    struct stat nv_identity[5], loader_identity, owner_identity;
    gchar *catalog_sha256;
};

G_DEFINE_TYPE (Pecm30SpeechPlatform, pecm30_speech_platform, G_TYPE_OBJECT)

static gboolean
platform_error (GError **error, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, message);
    return FALSE;
}

static gboolean
platform_errno (GError **error, const gchar *operation)
{
    int saved = errno;

    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", operation, g_strerror (saved));
    return FALSE;
}

static gboolean
platform_same (const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino &&
        first->st_rdev == second->st_rdev && first->st_uid == second->st_uid &&
        first->st_gid == second->st_gid && first->st_mode == second->st_mode;
}

static int
platform_open (const gchar *path, gboolean directory, GError **error)
{
    g_auto(GStrv) parts = g_strsplit (path + 1, "/", -1);
    int parent = open ("/", O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW), descriptor = -1;

    for (guint index = 0; parent >= 0 && parts[index]; index++) {
        struct stat metadata;
        gboolean last = parts[index + 1] == NULL;

        if (fstat (parent, &metadata) < 0) {
            platform_errno (error, "Inspect cold speech path ancestor");
            goto done;
        }
        if (metadata.st_uid || (metadata.st_mode & 0022) || !parts[index][0] ||
            !strcmp (parts[index], ".") || !strcmp (parts[index], "..")) {
            platform_error (error, "Cold speech asset has an unsafe path ancestor");
            goto done;
        }
        descriptor = openat (parent, parts[index], O_CLOEXEC | O_NOFOLLOW |
            (last ? O_RDONLY | O_NONBLOCK | (directory ? O_DIRECTORY : 0) : O_PATH | O_DIRECTORY));
        if (descriptor < 0) {
            platform_errno (error, "Open cold speech asset");
            goto done;
        }
        close (parent);
        parent = descriptor;
        descriptor = -1;
        if (last) {
            struct stat leaf;

            if (fstat (parent, &leaf) < 0) {
                platform_errno (error, "Inspect cold speech asset");
                goto done;
            }
            if (leaf.st_uid || (leaf.st_mode & 0022) ||
                (directory ? !S_ISDIR (leaf.st_mode) : !S_ISREG (leaf.st_mode) || leaf.st_nlink != 1)) {
                platform_error (error, "Cold speech asset is not root-controlled");
                goto done;
            }
            return parent;
        }
    }
    if (parent < 0)
        platform_errno (error, "Open cold speech root");
done:
    if (descriptor >= 0)
        close (descriptor);
    if (parent >= 0)
        close (parent);
    return -1;
}

static gchar *
platform_read_descriptor (int descriptor, gsize maximum, mode_t exact_mode, GError **error)
{
    struct stat before, after;
    gchar *bytes = NULL;
    gsize used = 0;
    gboolean success = FALSE;

    if (descriptor < 0) {
        platform_errno (error, "Open bounded cold speech identity");
        return NULL;
    }
    if (fstat (descriptor, &before) < 0) {
        platform_errno (error, "Inspect cold speech identity");
        goto done;
    }
    if (!S_ISREG (before.st_mode) || before.st_uid || (before.st_mode & 0022) ||
        (exact_mode && ((before.st_mode & 07777) != exact_mode || before.st_nlink != 1))) {
        platform_error (error, "Cold speech identity is not a trusted regular file");
        goto done;
    }
    bytes = g_malloc0 (maximum + 2);
    while (used < maximum + 1) {
        ssize_t count = read (descriptor, bytes + used, maximum + 1 - used);

        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            platform_errno (error, "Read cold speech identity");
            goto done;
        }
        if (!count)
            break;
        used += count;
    }
    if (!used || used > maximum || memchr (bytes, 0, used) || !g_str_is_ascii (bytes) ||
        fstat (descriptor, &after) < 0 || !platform_same (&before, &after) ||
        before.st_size != after.st_size || before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_nlink != after.st_nlink ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec || before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec != after.st_ctim.tv_nsec) {
        platform_error (error, "Cold speech identity is empty, changed, oversized or not canonical ASCII");
        goto done;
    }
    g_strchomp (bytes);
    success = TRUE;
done:
    close (descriptor);
    if (!success)
        g_clear_pointer (&bytes, g_free);
    return bytes;
}

static gchar *
platform_read (int directory, const gchar *name, gsize maximum, GError **error)
{
    return platform_read_descriptor (openat (directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK),
        maximum, 0, error);
}

static gboolean
platform_text (int directory, const gchar *name, const gchar *expected, GError **error)
{
    g_autofree gchar *observed = platform_read (directory, name, 64, error);

    return observed && (!g_strcmp0 (observed, expected) ||
        platform_error (error, "Speech provider health, NV write policy or cold owner state changed"));
}

static gboolean
platform_uint (const gchar *text, guint64 maximum, guint64 *value)
{
    if (!text || !text[0] || text[0] == '0')
        return FALSE;
    for (const gchar *cursor = text; *cursor; cursor++)
        if (!g_ascii_isdigit (*cursor))
            return FALSE;
    return g_ascii_string_to_unsigned (text, 10, 1, maximum, value, NULL);
}

static gboolean
platform_capabilities (GError **error)
{
    struct __user_cap_header_struct header = {.version = _LINUX_CAPABILITY_VERSION_3};
    struct __user_cap_data_struct data[2] = {{0}};

    if (geteuid () || getuid () || prctl (PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 ||
        syscall (SYS_capget, &header, data) < 0)
        return platform_error (error, "Cold speech requires root with NoNewPrivileges and inspectable capabilities");
    if (data[0].effective != PECM30_SPEECH_CAPABILITIES || data[0].permitted != PECM30_SPEECH_CAPABILITIES ||
        data[0].inheritable || data[1].effective || data[1].permitted || data[1].inheritable)
        return platform_error (error, "Cold speech requires exactly NET_ADMIN/SYS_ADMIN/RAWIO/SETUID/SETGID, with no inherited caps");
    for (guint capability = 0; capability < 64; capability++) {
        int bounded = prctl (PR_CAPBSET_READ, capability, 0, 0, 0);
        int bounded_error = errno;
        int ambient = prctl (PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, capability, 0, 0);
        int ambient_error = errno;
        gboolean expected = capability < 32 && (PECM30_SPEECH_CAPABILITIES & (1U << capability));

        if ((bounded < 0 && (bounded_error != EINVAL || expected)) || (bounded >= 0 && bounded != expected) ||
            ambient > 0 || (ambient < 0 && ambient_error != EINVAL))
            return platform_error (error, "Cold speech refuses excess bounding/ambient capabilities or unavailable required privileges");
    }
    return TRUE;
}

static gboolean
platform_nv (Pecm30SpeechPlatform *self, gboolean opening, GError **error)
{
    for (guint index = 0; index < G_N_ELEMENTS (nv_names); index++) {
        g_autofree gchar *path = g_build_filename ("/dev/disk/by-partlabel", nv_names[index], NULL);
        struct stat metadata, named;
        guint64 size = 0;
        int readonly = 0;

        if (opening)
            self->nv[index] = open (path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (self->nv[index] < 0 || fstat (self->nv[index], &metadata) < 0 || stat (path, &named) < 0 ||
            !S_ISBLK (metadata.st_mode) || metadata.st_uid || (metadata.st_mode & 0002) ||
            !platform_same (&metadata, &named) || (!opening && !platform_same (&metadata, &self->nv_identity[index])) ||
            ioctl (self->nv[index], BLKGETSIZE64, &size) || size != nv_sizes[index] ||
            ioctl (self->nv[index], BLKROGET, &readonly) || readonly != 1)
            return platform_error (error, "All five original NV blocks must remain pinned, distinct, correctly sized and read-only; speech cannot repair protection");
        if (opening)
            self->nv_identity[index] = metadata;
        for (guint previous = 0; previous < index; previous++)
            if (self->nv_identity[previous].st_rdev == metadata.st_rdev)
                return platform_error (error, "Original NV partition labels alias a device");
    }
    return TRUE;
}

static gboolean
platform_provider (Pecm30SpeechPlatform *self, const Pecm30SpeechScope *scope, GError **error)
{
    static const struct { gboolean owner; const gchar *name, *value; } health[] = {
        {TRUE, "available", "Y"}, {TRUE, "pinned", "Y"}, {TRUE, "client_ready", "Y"},
        {TRUE, "release_attempted", "N"}, {TRUE, "last_error", "0"}, {TRUE, "fault_events", "0"},
        {FALSE, "speech_port", "Y"}, {FALSE, "speech_online", "Y"},
        {FALSE, "speech_fault", "0"}, {FALSE, "md_exceptions", "0"}, {FALSE, "md_src_error", "0"},
        {FALSE, "ccism_hs2_seen", "Y"}, {FALSE, "svc_irq_active", "Y"}, {FALSE, "fs_write_inplace", "0"},
    };
    g_autofree gchar *binding = NULL, *epoch = NULL, *generation = NULL, *loader_generation = NULL;
    struct stat loader, owner;
    guint64 observed_epoch, observed_generation, observed_loader;

    if (self->thread != g_thread_self () || !self->enabled || !scope ||
        g_strcmp0 (scope->binding, self->scope.binding) || scope->epoch != self->scope.epoch ||
        scope->generation != self->scope.generation || scope->timeout_ms != self->scope.timeout_ms)
        return platform_error (error, "Cold speech platform refuses a foreign thread/scope or retired owner");
    binding = self->load_binding (error);
    if (!binding)
        return FALSE;
    if (g_strcmp0 (binding, self->scope.binding) ||
        stat ("/sys/module/pecm30_md_loader/parameters", &loader) ||
        stat ("/sys/module/pecm30_md_resource_owner/parameters", &owner) ||
        !platform_same (&loader, &self->loader_identity) || !platform_same (&owner, &self->owner_identity))
        return platform_error (error, "Cold speech physical binding or provider directory incarnation changed");
    epoch = platform_read (self->loader, "speech_epoch", 32, error);
    if (!epoch)
        return FALSE;
    generation = platform_read (self->owner, "generation", 32, error);
    if (!generation)
        return FALSE;
    loader_generation = platform_read (self->loader, "resource_generation", 32, error);
    if (!loader_generation)
        return FALSE;
    if (!platform_uint (epoch, G_MAXUINT32, &observed_epoch) || observed_epoch != scope->epoch ||
        !platform_uint (generation, G_MAXINT32, &observed_generation) || observed_generation != scope->generation ||
        !platform_uint (loader_generation, G_MAXINT32, &observed_loader) || observed_loader != scope->generation)
        return platform_error (error, "Cold speech epoch/resource generation is stale or noncanonical");
    for (guint index = 0; index < G_N_ELEMENTS (health); index++)
        if (!platform_text (health[index].owner ? self->owner : self->loader, health[index].name, health[index].value, error))
            return FALSE;
    gboolean released = self->backend && pecm30_speech_backend_release_returned (self->backend);
    if (self->retired && !released)
        return platform_error (error, "Retired speech owner lost its terminal transport state");
    return platform_text (self->loader, "speech_released", released ? "Y" : "N", error) &&
           platform_capabilities (error) && platform_nv (self, FALSE, error);
}

static gboolean
platform_validate (GObject *owner, const Pecm30SpeechScope *scope, GError **error)
{
    return platform_provider (PECM30_SPEECH_PLATFORM (owner), scope, error);
}

static gboolean
config_number (GKeyFile *file, const gchar *key, guint64 minimum, guint64 maximum, guint *value, GError **error)
{
    g_autoptr(GError) failure = NULL;
    guint64 observed = g_key_file_get_uint64 (file, "speech", key, &failure);

    if (failure || observed < minimum || observed > maximum)
        return platform_error (error, "Cold speech configuration integer is missing or outside supported bounds");
    *value = (guint) observed;
    return TRUE;
}

static gboolean
platform_config (Pecm30SpeechPlatform *self, Pecm30SpeechBackendConfig *config, GError **error)
{
    g_autoptr(GKeyFile) file = g_key_file_new ();
    g_autofree gchar *bytes = NULL, *policy = NULL;
    g_autoptr(GError) failure = NULL;
    g_auto(GStrv) groups = NULL, keys = NULL;
    struct stat metadata;
    guint schema, rate, output;
    gsize count;
    int descriptor = platform_open (PECM30_SPEECH_CONFIG, FALSE, &failure);

    if (descriptor < 0) {
        if (g_error_matches (failure, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
            return TRUE;
        g_propagate_error (error, g_steal_pointer (&failure));
        return FALSE;
    }
    if (fstat (descriptor, &metadata) || (metadata.st_mode & 07777) != 0600 || metadata.st_size <= 0 || metadata.st_size > 8192) {
        close (descriptor);
        return platform_error (error, "Cold speech opt-in requires a bounded root:0600 single-link configuration");
    }
    bytes = platform_read_descriptor (descriptor, 8192, 0600, error);
    if (!bytes || !g_key_file_load_from_data (file, bytes, strlen (bytes), G_KEY_FILE_NONE, error))
        return FALSE;
    groups = g_key_file_get_groups (file, &count);
    if (count != 1 || g_strcmp0 (groups[0], "speech") ||
        !config_number (file, "schema", 1, 1, &schema, error))
        return error && *error ? FALSE : platform_error (error, "Unknown cold speech configuration schema");
    self->enabled = g_key_file_get_boolean (file, "speech", "enabled", &failure);
    keys = g_key_file_get_keys (file, "speech", &count, error);
    if (failure || !keys || count != (self->enabled ? 9U : 2U))
        return error && *error ? FALSE : platform_error (error, "Cold speech configuration has duplicate, missing or unsupported keys");
    if (!self->enabled)
        return TRUE;
    policy = g_key_file_get_string (file, "speech", "policy", NULL);
    self->catalog_sha256 = g_key_file_get_string (file, "speech", "catalog-sha256", NULL);
    self->follow_jack = !g_strcmp0 (policy, "handset-wired-cold-idle");
    self->claim_on_bind = self->follow_jack || !g_strcmp0 (policy, "handset-nonbt-cold-idle");
    if ((!self->claim_on_bind && g_strcmp0 (policy, "fixed-profile-bringup")) || !self->catalog_sha256 || strlen (self->catalog_sha256) != 64 ||
        !config_number (file, "sample-rate", 8000, 48000, &rate, error) ||
        !config_number (file, "output-device", 1, 8, &output, error) ||
        !config_number (file, "volume", 0, 6, &config->volume, error) ||
        !config_number (file, "operation-timeout-ms", 100, 30000, &self->scope.timeout_ms, error) ||
        !config_number (file, "ack-timeout-ms", 100, 30000, &config->ack_timeout_ms, error))
        return error && *error ? FALSE : platform_error (error, "Cold speech needs a pinned fixed-profile bring-up policy");
    if ((self->claim_on_bind && rate != 48000) ||
        (self->follow_jack && (output != 1 || config->volume)) ||
        (rate != 8000 && rate != 16000 && rate != 32000 && rate != 48000) ||
        (output != 1 && output != 2 && output != 4 && output != 8))
        return platform_error (error, "Cold speech profile/rate is unsupported; no guessed negotiated fallback");
    self->configured_rate = rate;
    self->configured_output = output;
    self->configured_volume = config->volume;
    config->follow_jack = self->follow_jack;
    config->speech = (struct pecm30_speech_info_config) {.sample_rate = rate, .output_device = output};
    return TRUE;
}

Pecm30SpeechPlatform *
pecm30_speech_platform_new (GDBusConnection *system_bus, Pecm30SpeechBindingLoad load_binding, GError **error)
{
    g_autoptr(Pecm30SpeechPlatform) self = g_object_new (PECM30_TYPE_SPEECH_PLATFORM, NULL);
    g_autoptr(Pecm30SpeechParameterPool) parameters = NULL;
    Pecm30SpeechBackendConfig config = {0};
    g_autofree gchar *epoch = NULL, *generation = NULL, *serial = NULL;
    g_auto(GStrv) fields = NULL;
    struct group group, *audio = NULL;
    gchar buffer[16384];
    guint64 parsed_epoch, parsed_generation, binding_generation;
    int pool = -1, journal = -1, media = -1;
    gboolean success = FALSE;

    if (!platform_config (self, &config, error))
        return NULL;
    if (!self->enabled)
        return g_steal_pointer (&self);
    if (!load_binding || !G_IS_DBUS_CONNECTION (system_bus) || g_dbus_connection_is_closed (system_bus) ||
        !platform_capabilities (error)) {
        if (error && !*error)
            platform_error (error, "Cold speech needs an explicit physical identity loader and live system bus");
        return NULL;
    }
    self->load_binding = load_binding;
    self->scope.binding = load_binding (error);
    if (!self->scope.binding)
        return NULL;
    if (!pecm30_identity_get (&serial, error))
        return NULL;
    fields = g_strsplit (self->scope.binding, ":", -1);
    if (g_strv_length (fields) != 5 || !g_uuid_string_is_valid (fields[0]) ||
        g_strcmp0 (fields[1], serial) || !platform_uint (fields[4], G_MAXINT32, &binding_generation)) {
        platform_error (error, "Cold speech physical binding has a foreign serial or unsupported generation");
        return NULL;
    }
    self->loader = platform_open ("/sys/module/pecm30_md_loader/parameters", TRUE, error);
    if (self->loader < 0)
        return NULL;
    self->owner = platform_open ("/sys/module/pecm30_md_resource_owner/parameters", TRUE, error);
    if (self->owner < 0 || fstat (self->loader, &self->loader_identity) || fstat (self->owner, &self->owner_identity)) {
        if (error && !*error)
            platform_errno (error, "Pin cold speech provider directories");
        return NULL;
    }
    epoch = platform_read (self->loader, "speech_epoch", 32, error);
    if (!epoch)
        return NULL;
    generation = platform_read (self->owner, "generation", 32, error);
    if (!generation)
        return NULL;
    if (!platform_uint (epoch, G_MAXUINT32, &parsed_epoch) ||
        !platform_uint (generation, G_MAXINT32, &parsed_generation) || parsed_generation != binding_generation) {
        platform_error (error, "Cold speech must read back the actual nonzero epoch and matching resource generation");
        return NULL;
    }
    self->scope.epoch = parsed_epoch;
    self->scope.generation = parsed_generation;
    if (!platform_nv (self, TRUE, error) || !platform_text (self->loader, "speech_client", "N", error) ||
        !platform_provider (self, &self->scope, error))
        return NULL;
    if (getgrnam_r ("audio", &group, buffer, sizeof (buffer), &audio) || !audio) {
        platform_error (error, "Cold speech audio group is unavailable");
        return NULL;
    }
    pool = platform_open (PECM30_SPEECH_PARAMETERS, TRUE, error);
    if (pool < 0)
        goto done;
    parameters = pecm30_speech_parameter_pool_new_from_fd (pool, self->catalog_sha256, error);
    if (!parameters)
        goto done;
    journal = platform_open (PECM30_SPEECH_JOURNAL, TRUE, error);
    if (journal < 0)
        goto done;
    {
        struct stat metadata;
        const gchar *intents[] = {"intent", "intent.next"};

        if (fstat (journal, &metadata) || (metadata.st_mode & 07777) != 0700) {
            platform_error (error, "Cold speech owner journal must be root:0700");
            goto done;
        }
        for (guint index = 0; index < G_N_ELEMENTS (intents); index++) {
            if (!fstatat (journal, intents[index], &metadata, AT_SYMLINK_NOFOLLOW) || errno != ENOENT) {
                platform_error (error, "Cold speech refuses an existing or interrupted owner intent; no automatic adoption");
                goto done;
            }
        }
        if (!fstatat (journal, "owner.lock", &metadata, AT_SYMLINK_NOFOLLOW)) {
            struct stat opened;
            int lock;
            gboolean valid;

            if (!S_ISREG (metadata.st_mode) || metadata.st_uid || metadata.st_nlink != 1 ||
                (metadata.st_mode & 07777) != 0600 || metadata.st_size) {
                platform_error (error, "Cold speech journal has an untrusted ownership lock");
                goto done;
            }
            lock = openat (journal, "owner.lock", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            valid = lock >= 0 && !fstat (lock, &opened) && platform_same (&metadata, &opened) &&
                opened.st_nlink == 1 && !opened.st_size && !flock (lock, LOCK_SH | LOCK_NB);
            if (lock >= 0)
                close (lock);
            if (!valid) {
                platform_error (error, "Cold speech cannot take over a live journal lock");
                goto done;
            }
        } else if (errno != ENOENT) {
            platform_errno (error, "Inspect cold speech journal lock");
            goto done;
        }
    }
    {
        g_autoptr(GBytes) blob = NULL;
        Pecm30SpeechParameterIdentity identity;
        struct stat metadata;
        int helper = platform_open (PECM30_SPEECH_HELPER, FALSE, error);

        if (helper < 0)
            goto done;
        if (fstat (helper, &metadata) || !(metadata.st_mode & 0111) || (metadata.st_mode & 06000)) {
            close (helper);
            platform_error (error, "Cold speech helper must be a normal root-controlled executable without set-ID bits");
            goto done;
        }
        close (helper);
        if (!pecm30_speech_parameter_pool_select (parameters, config.speech.output_device, config.volume, &blob, &identity, error))
            goto done;
        if (config.follow_jack) {
            for (guint output = 4; output <= 8; output *= 2) {
                g_clear_pointer (&blob, g_bytes_unref);
                if (!pecm30_speech_parameter_pool_select (parameters, output, config.volume, &blob, &identity, error))
                    goto done;
            }
        }
    }
    media = platform_open (PECM30_MEDIA_GATE_DIRECTORY, TRUE, error);
    if (media < 0)
        goto done;
    config.scope = self->scope;
    config.system_bus = system_bus;
    config.parameters = parameters;
    config.journal_directory = journal;
    config.media_directory = media;
    config.media_directory_path = PECM30_MEDIA_GATE_DIRECTORY;
    config.media_group = group.gr_gid;
    config.user_bus_helper = PECM30_SPEECH_HELPER;
    self->backend = pecm30_speech_backend_new (G_OBJECT (self), &config, platform_validate, error);
    success = self->backend != NULL;
done:
    if (media >= 0)
        close (media);
    if (journal >= 0)
        close (journal);
    if (pool >= 0)
        close (pool);
    return success ? g_steal_pointer (&self) : NULL;
}

static gboolean
native_validate (gpointer data, const Pecm30SpeechScope *scope, GError **error)
{
    Pecm30SpeechPlatform *self = data;

    if (!self->backend)
        return platform_error (error, "Cold speech platform has no enabled backend");
    if (self->retired)
        return platform_provider (self, scope, error);
    return pecm30_speech_backend_get_ops ()->validate (self->backend, scope, error);
}

static gboolean native_retire (gpointer data, GError **error) { return pecm30_speech_platform_retire (data, error); }
static void native_start (gpointer data, const Pecm30SpeechScope *scope, GAsyncReadyCallback callback, gpointer user_data) { Pecm30SpeechPlatform *self = data; pecm30_speech_backend_get_ops ()->start (self->backend, scope, callback, user_data); }
static gboolean native_start_finish (gpointer data, GAsyncResult *result, Pecm30SpeechProof *proof, GError **error) { Pecm30SpeechPlatform *self = data; return pecm30_speech_backend_get_ops ()->start_finish (self->backend, result, proof, error); }
static void native_request_stop (gpointer data) { Pecm30SpeechPlatform *self = data; pecm30_speech_backend_get_ops ()->request_stop (self->backend); }
static void native_stop (gpointer data, const Pecm30SpeechScope *scope, const Pecm30SpeechProof *active, GAsyncReadyCallback callback, gpointer user_data) { Pecm30SpeechPlatform *self = data; pecm30_speech_backend_get_ops ()->stop (self->backend, scope, active, callback, user_data); }
static gboolean native_stop_finish (gpointer data, GAsyncResult *result, Pecm30SpeechProof *proof, GError **error) { Pecm30SpeechPlatform *self = data; return pecm30_speech_backend_get_ops ()->stop_finish (self->backend, result, proof, error); }
static void native_fault_handler (gpointer data, Pecm30SpeechBackendFault handler, gpointer user_data) { Pecm30SpeechPlatform *self = data; pecm30_speech_backend_get_ops ()->set_fault_handler (self->backend, handler, user_data); }

const Pecm30SpeechBackendOps *
pecm30_speech_platform_get_ops (void)
{
    static const Pecm30SpeechBackendOps ops = {
        .validate = native_validate, .start = native_start, .start_finish = native_start_finish,
        .request_stop = native_request_stop, .stop = native_stop, .stop_finish = native_stop_finish,
        .set_fault_handler = native_fault_handler, .retire = native_retire,
    };
    return &ops;
}

gboolean pecm30_speech_platform_enabled (Pecm30SpeechPlatform *self) { return self->enabled && self->backend != NULL; }
gboolean pecm30_speech_platform_claim_on_bind (Pecm30SpeechPlatform *self) { return self->claim_on_bind; }
void pecm30_speech_platform_watch_idle (Pecm30SpeechPlatform *self, GObject *owner, GCallback callback)
{
    g_signal_connect_object (self->backend, "idle-claimed", callback, owner, G_CONNECT_SWAPPED);
}
const Pecm30SpeechScope *pecm30_speech_platform_scope (Pecm30SpeechPlatform *self) { return &self->scope; }

gboolean
pecm30_speech_platform_begin_idle_claim (Pecm30SpeechPlatform *self, GError **error)
{
    if (!pecm30_speech_platform_enabled (self) || self->retired)
        return platform_error (error, "Cold speech idle claim requires an enabled live platform");
    return pecm30_speech_backend_begin_idle_claim (self->backend, error);
}

gboolean
pecm30_speech_platform_retire (Pecm30SpeechPlatform *self, GError **error)
{
    if (!self->backend || !platform_provider (self, &self->scope, error))
        return error && *error ? FALSE : platform_error (error, "Cold speech has no original live backend to retire");
    if (self->retired)
        return TRUE;
    if (!pecm30_speech_backend_retire (self->backend, error))
        return FALSE;
    self->retired = TRUE;
    return platform_provider (self, &self->scope, error);
}

GVariant *
pecm30_speech_platform_configured_profile (Pecm30SpeechPlatform *self)
{
    GVariantBuilder profile;

    g_variant_builder_init (&profile, G_VARIANT_TYPE_VARDICT);
    if (self->backend) {
        g_variant_builder_add (&profile, "{sv}", "policy", g_variant_new_string (
            self->follow_jack ? "handset-wired-cold-idle" :
            self->claim_on_bind ? "handset-nonbt-cold-idle" : "fixed-profile-bringup"));
        g_variant_builder_add (&profile, "{sv}", "modem-pcm-hz", g_variant_new_uint32 (self->configured_rate));
        g_variant_builder_add (&profile, "{sv}", "output-device", g_variant_new_uint32 (self->configured_output));
        g_variant_builder_add (&profile, "{sv}", "volume", g_variant_new_uint32 (self->configured_volume));
    }
    return g_variant_ref_sink (g_variant_builder_end (&profile));
}

GVariant *
pecm30_speech_platform_snapshot (Pecm30SpeechPlatform *self)
{
    GVariantBuilder status;

    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "cold-opt-in", g_variant_new_boolean (self->enabled));
    g_variant_builder_add (&status, "{sv}", "backend-created", g_variant_new_boolean (self->backend != NULL));
    g_variant_builder_add (&status, "{sv}", "retired", g_variant_new_boolean (self->retired));
    g_variant_builder_add (&status, "{sv}", "negotiated-profile", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "epoch", g_variant_new_uint32 (self->scope.epoch));
    g_variant_builder_add (&status, "{sv}", "generation", g_variant_new_uint32 (self->scope.generation));
    if (self->backend) {
        g_autoptr(GVariant) backend = pecm30_speech_backend_snapshot (self->backend);
        g_autoptr(GVariant) profile = pecm30_speech_platform_configured_profile (self);

        g_variant_builder_add (&status, "{sv}", "configured-profile", profile);
        g_variant_builder_add (&status, "{sv}", "backend", backend);
    }
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

static void
pecm30_speech_platform_dispose (GObject *object)
{
    Pecm30SpeechPlatform *self = PECM30_SPEECH_PLATFORM (object);

    g_clear_object (&self->backend);
    for (guint index = 0; index < G_N_ELEMENTS (self->nv); index++) {
        if (self->nv[index] >= 0)
            close (self->nv[index]);
        self->nv[index] = -1;
    }
    if (self->loader >= 0)
        close (self->loader);
    if (self->owner >= 0)
        close (self->owner);
    self->loader = self->owner = -1;
    G_OBJECT_CLASS (pecm30_speech_platform_parent_class)->dispose (object);
}

static void
pecm30_speech_platform_finalize (GObject *object)
{
    Pecm30SpeechPlatform *self = PECM30_SPEECH_PLATFORM (object);

    g_free ((gchar *) self->scope.binding);
    g_free (self->catalog_sha256);
    g_thread_unref (self->thread);
    G_OBJECT_CLASS (pecm30_speech_platform_parent_class)->finalize (object);
}

static void
pecm30_speech_platform_class_init (Pecm30SpeechPlatformClass *klass)
{
    G_OBJECT_CLASS (klass)->dispose = pecm30_speech_platform_dispose;
    G_OBJECT_CLASS (klass)->finalize = pecm30_speech_platform_finalize;
}

static void
pecm30_speech_platform_init (Pecm30SpeechPlatform *self)
{
    self->thread = g_thread_ref (g_thread_self ());
    self->loader = self->owner = -1;
    for (guint index = 0; index < G_N_ELEMENTS (self->nv); index++)
        self->nv[index] = -1;
}

#include <glib.h>
#include "pecm30-identity.h"

static void
test_parse_values_accepts_matching_values (void)
{
    const gchar *values[] = {"PECM30TEST000001", "PECM30TEST000001"};
    g_autofree gchar *serial = NULL;
    g_autoptr(GError) error = NULL;

    g_assert_true (pecm30_identity_parse_values (values, G_N_ELEMENTS (values), &serial, &error));
    g_assert_no_error (error);
    g_assert_cmpstr (serial, ==, "PECM30TEST000001");
}

static void
test_parse_values_rejects_invalid_or_conflicting_values (void)
{
    const gchar *empty[] = {""};
    const gchar *space[] = {"PECM30 TEST"};
    const gchar *conflict[] = {"PECM30TEST000001", "PECM30TEST000002"};
    const gchar *too_long[] = {"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"};
    g_autoptr(GError) error = NULL;

    g_assert_false (pecm30_identity_parse_values (empty, G_N_ELEMENTS (empty), NULL, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);
    g_assert_false (pecm30_identity_parse_values (space, G_N_ELEMENTS (space), NULL, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);
    g_assert_false (pecm30_identity_parse_values (conflict, G_N_ELEMENTS (conflict), NULL, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);
    g_assert_false (pecm30_identity_parse_values (too_long, G_N_ELEMENTS (too_long), NULL, &error));
    g_assert_nonnull (error);
}

static void
test_parse_cmdline (void)
{
    g_autofree gchar *serial = NULL;
    g_autoptr(GError) error = NULL;

    g_assert_true (pecm30_identity_parse_cmdline (
        "console=tty0 androidboot.serialno=PECM30TEST000001 oplusboot.serialno=PECM30TEST000001", &serial, &error));
    g_assert_no_error (error);
    g_assert_cmpstr (serial, ==, "PECM30TEST000001");
    g_clear_pointer (&serial, g_free);

    g_assert_false (pecm30_identity_parse_cmdline (
        "androidboot.serialno=PECM30TEST000001 oplusboot.serialno=PECM30TEST000002", &serial, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);

    g_assert_false (pecm30_identity_parse_cmdline ("console=tty0", &serial, &error));
    g_assert_nonnull (error);
}

static void
test_regex_escape (void)
{
    g_autofree gchar *escaped = pecm30_identity_regex_escape ("PECM+30.01");

    g_assert_cmpstr (escaped, ==, "PECM\\+30\\.01");
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/identity/values-ok", test_parse_values_accepts_matching_values);
    g_test_add_func ("/identity/values-invalid", test_parse_values_rejects_invalid_or_conflicting_values);
    g_test_add_func ("/identity/cmdline", test_parse_cmdline);
    g_test_add_func ("/identity/regex-escape", test_regex_escape);
    return g_test_run ();
}

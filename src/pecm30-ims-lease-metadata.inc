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
pecm30_ims_notify_lease_prepare (Pecm30ImsNotifyLease *lease, guint original,
                                 const gchar *transaction, GError **error)
{
    if (lease->record || lease->removing || lease->transaction || original > IMS_NOTIFY_ORIGINAL_MAX ||
        !canonical_transaction (transaction))
        return lease_error (error, "IMS notification metadata requires a fresh lease and canonical transaction/original mode");
    if (!pecm30_ims_notify_lease_validate (lease, lease->binding, error))
        return FALSE;
    lease->original = original;
    lease->transaction = g_strdup (transaction);
    return TRUE;
}

gint
pecm30_ims_notify_lease_original (Pecm30ImsNotifyLease *lease)
{
    return lease->transaction ? (gint) lease->original : -1;
}

const gchar *
pecm30_ims_notify_lease_transaction (Pecm30ImsNotifyLease *lease)
{
    return lease->transaction;
}

gboolean
pecm30_ims_notify_lease_busy (Pecm30ImsNotifyLease *lease)
{
    return !lease->transaction || lease->busy;
}

gboolean
pecm30_ims_notify_lease_mark_busy (Pecm30ImsNotifyLease *lease, const gchar *binding,
                                   gboolean busy, GError **error)
{
    if (!lease->transaction || !lease->record || !pecm30_ims_notify_lease_validate (lease, binding, error)) {
        if (!error || !*error)
            lease_error (error, "IMS notification command boundary needs an owned v2 intent");
        return FALSE;
    }
    lease->busy = !!busy;
    return pecm30_ims_notify_lease_claim (lease, binding, error);
}

static gchar *
make_record (Pecm30ImsNotifyLease *lease, guint64 pid, guint64 start)
{
    if (lease->transaction)
        return g_strdup_printf ("PECM30-IMS-NOTIFY2\n%s\n%" G_GUINT64_FORMAT "\n%" G_GUINT64_FORMAT "\n%u\n%u\n%s\n%u\n",
                                lease->binding, pid, start, lease->original, lease->target, lease->transaction, lease->busy);
    return g_strdup_printf ("PECM30-IMS-NOTIFY1\n%s\n%" G_GUINT64_FORMAT "\n%" G_GUINT64_FORMAT "\n0\n%u\n",
                            lease->binding, pid, start, lease->target);
}

static gboolean
record_parse (Pecm30ImsNotifyLease *lease, GError **error)
{
    g_auto(GStrv) fields = g_strsplit (lease->record, "\n", -1);
    g_autofree gchar *canonical = NULL;
    g_autoptr(GError) probe_error = NULL;
    guint64 pid, start, current_start;
    gboolean zombie;
    guint count = g_strv_length (fields);

    if ((count != 7 && count != 9) || g_strcmp0 (fields[1], lease->binding) ||
        !positive_number (fields[2], G_MAXINT, &pid) || !positive_number (fields[3], G_MAXUINT64, &start))
        return lease_error (error, "IMS notification lease is malformed or belongs to another boot/target/modem generation");
    if (count == 9) {
        if (g_strcmp0 (fields[0], "PECM30-IMS-NOTIFY2") || strlen (fields[4]) != 1 ||
            fields[4][0] < '0' || fields[4][0] > '0' + IMS_NOTIFY_ORIGINAL_MAX || !canonical_transaction (fields[6]) ||
            (g_strcmp0 (fields[7], "0") && g_strcmp0 (fields[7], "1")))
            return lease_error (error, "IMS notification recovery metadata is invalid");
        lease->original = fields[4][0] - '0';
        lease->transaction = g_strdup (fields[6]);
        lease->busy = !g_strcmp0 (fields[7], "1");
    } else if (g_strcmp0 (fields[0], "PECM30-IMS-NOTIFY1"))
        return lease_error (error, "IMS notification lease format is unsupported");
    canonical = make_record (lease, pid, start);
    if (g_strcmp0 (canonical, lease->record))
        return lease_error (error, "IMS notification lease original/target or canonical format mismatch");
    if (process_start ((pid_t) pid, &current_start, &zombie, &probe_error)) {
        if (current_start == start && !zombie && pid != (guint64) getpid ())
            return lease_error (error, "IMS notification lease belongs to another live process");
    } else if (!g_error_matches (probe_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ||
               kill ((pid_t) pid, 0) == 0 || errno != ESRCH)
        return lease_error (error, "IMS notification prior owner death could not be established");
    return TRUE;
}

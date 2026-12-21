#ifndef PECM30_IMS_VOICE_H
#define PECM30_IMS_VOICE_H

#include <glib.h>
#include <string.h>

typedef struct {
    guint sequence;
    gint64 until;
} Pecm30VoiceNotice;

typedef struct {
    MMCallDirection direction;
    MMCallState state;
    gint64 seed_until;
    gboolean seeded;
    Pecm30VoiceNotice recent[4];
    gchar number[34];
} Pecm30VoiceSlot;

typedef struct {
    guint64 epoch;
    guint64 revision;
    guint refresh_retries;
    Pecm30VoiceSlot slots[7];
} Pecm30VoiceCalls;

typedef struct {
    guint index;
    gchar number[34];
} Pecm30VoiceHint;

static inline void
pecm30_voice_reset (Pecm30VoiceCalls *calls, guint64 epoch)
{
    *calls = (Pecm30VoiceCalls) { .epoch = epoch, .revision = calls->revision + 1 };
}

static inline gboolean
pecm30_voice_seed (Pecm30VoiceSlot *slot, guint sequence, gint64 now)
{
    if (slot->state != MM_CALL_STATE_UNKNOWN)
        return FALSE;
    for (guint index = 0; index < G_N_ELEMENTS (slot->recent); index++) {
        if (slot->recent[index].until > now && slot->recent[index].sequence == sequence)
            return FALSE;
    }
    memmove (slot->recent + 1, slot->recent, sizeof (slot->recent) - sizeof (slot->recent[0]));
    slot->recent[0] = (Pecm30VoiceNotice) { sequence, now + 60 * G_USEC_PER_SEC };
    slot->direction = MM_CALL_DIRECTION_INCOMING;
    slot->seed_until = now + 30 * G_USEC_PER_SEC;
    slot->seeded = TRUE;
    return TRUE;
}

static inline void
pecm30_voice_retire (Pecm30VoiceSlot *slot, gint64 now)
{
    if (slot->seeded && slot->direction == MM_CALL_DIRECTION_INCOMING &&
        (slot->state != MM_CALL_STATE_UNKNOWN || slot->seed_until > now))
        slot->recent[0].until = now + 60 * G_USEC_PER_SEC;
    slot->direction = MM_CALL_DIRECTION_UNKNOWN;
    slot->state = MM_CALL_STATE_UNKNOWN;
    slot->seed_until = 0;
    slot->seeded = FALSE;
    slot->number[0] = '\0';
}

static inline gboolean
pecm30_voice_quiet (const Pecm30VoiceSlot *slot, gint64 now)
{
    for (guint index = 0; index < G_N_ELEMENTS (slot->recent); index++) {
        if (slot->recent[index].until > now)
            return FALSE;
    }
    return TRUE;
}

static inline gboolean
pecm30_voice_live (const Pecm30VoiceCalls *calls)
{
    for (guint index = 0; index < G_N_ELEMENTS (calls->slots); index++) {
        if (calls->slots[index].direction != MM_CALL_DIRECTION_UNKNOWN ||
            calls->slots[index].state != MM_CALL_STATE_UNKNOWN)
            return TRUE;
    }
    return FALSE;
}

static inline gboolean
pecm30_voice_uint (const gchar *text, guint *value)
{
    guint64 parsed;

    if (!g_ascii_string_to_unsigned (text, 10, 0, G_MAXUINT, &parsed, NULL))
        return FALSE;
    *value = (guint) parsed;
    return TRUE;
}

static inline guint
pecm30_voice_fields (gchar *cursor, gchar **fields, guint limit)
{
    guint count = 0;

    while (count < limit) {
        while (*cursor == ' ' || *cursor == '\t')
            cursor++;
        fields[count++] = cursor;
        if (*cursor == '"') {
            cursor++;
            while (*cursor && *cursor != '"')
                cursor++;
            if (!*cursor)
                return 0;
            cursor++;
            while (*cursor == ' ' || *cursor == '\t')
                cursor++;
            if (*cursor && *cursor != ',')
                return 0;
        } else {
            while (*cursor && *cursor != ',') {
                if (*cursor == '"')
                    return 0;
                cursor++;
            }
        }
        if (!*cursor) {
            g_strchomp (fields[count - 1]);
            return count;
        }
        *cursor++ = '\0';
        g_strchomp (fields[count - 1]);
    }
    return 0;
}

static gboolean
pecm30_voice_number (const gchar *field, gchar *number, gsize size)
{
    const gchar *start = field;
    gsize length = strlen (field);
    gsize digits;

    if (length >= 2 && field[0] == '"') {
        if (field[length - 1] != '"')
            return FALSE;
        start++;
        length -= 2;
    }
    digits = start[0] == '+';
    if (!length || length >= size || length <= digits ||
        strspn (start + digits, "0123456789") != length - digits)
        return FALSE;
    memcpy (number, start, length);
    number[length] = '\0';
    return TRUE;
}

static gboolean
pecm30_voice_event_hint (Pecm30VoiceCalls *calls, guint64 epoch, const gchar *wire, gint64 now,
                         Pecm30VoiceHint *hint)
{
    g_autofree gchar *body = NULL;
    gchar *fields[10];
    guint count, id, mode = 0, message = 0, sequence = 0;
    gboolean incoming;
    gboolean dialing;
    Pecm30VoiceSlot *slot;
    MMCallState next;
    gsize length;

    if (hint)
        *hint = (Pecm30VoiceHint) { 0 };
    if (!epoch || !wire)
        return FALSE;
    incoming = g_str_has_prefix (wire, "\r\n+EAIC:");
    if (!incoming && !g_str_has_prefix (wire, "\r\n+ECPI:"))
        return FALSE;
    length = strlen (wire);
    if (length <= 10 || length > 522 || !g_str_has_suffix (wire, "\r\n"))
        return FALSE;
    body = g_strndup (wire + 8, length - 10);
    for (const gchar *cursor = body; *cursor; cursor++) {
        if (*cursor != '\t' && ((guchar) *cursor < 32 || *cursor == 127))
            return FALSE;
    }
    count = pecm30_voice_fields (body, fields, incoming ? 8 : 10);
    if (count < (incoming ? 5u : 2u) || !pecm30_voice_uint (fields[0], &id) || !id ||
        id > G_N_ELEMENTS (calls->slots))
        return FALSE;
    if (incoming) {
        if (!pecm30_voice_uint (fields[3], &mode) || !pecm30_voice_uint (fields[4], &sequence))
            return FALSE;
    } else {
        if (!pecm30_voice_uint (fields[1], &message))
            return FALSE;
        if (count < 6 || !*fields[5]) {
            if (message != 133)
                return FALSE;
        } else if (!pecm30_voice_uint (fields[5], &mode))
            return FALSE;
        for (guint index = 2; index < MIN (count, 5u); index++) {
            guint value;
            if (*fields[index] && !pecm30_voice_uint (fields[index], &value))
                return FALSE;
        }
    }
    if (mode > 39)
        return FALSE;
    if (calls->epoch != epoch)
        pecm30_voice_reset (calls, epoch);
    slot = &calls->slots[id - 1];
    /* This firmware sends the dialing +ECPI 130 with a zero mode field; the remaining
     * progress messages carry mode 20. */
    dialing = !incoming && message == 130 && mode == 0 && count >= 7;
    if (!dialing && (mode != 20 || (!incoming && message == 133))) {
        if (slot->direction == MM_CALL_DIRECTION_UNKNOWN)
            return FALSE;
        pecm30_voice_retire (slot, now);
        calls->revision++;
        return TRUE;
    }
    if (incoming) {
        if (slot->state == MM_CALL_STATE_UNKNOWN)
            pecm30_voice_number (fields[1], slot->number, sizeof (slot->number));
        if (pecm30_voice_seed (slot, sequence, now))
            calls->revision++;
        return FALSE;
    }
    switch (message) {
    case 130:
        if (slot->state != MM_CALL_STATE_UNKNOWN || slot->seed_until > now)
            return FALSE;
        slot->direction = MM_CALL_DIRECTION_OUTGOING;
        next = MM_CALL_STATE_DIALING;
        break;
    case 0:
        if (slot->state != MM_CALL_STATE_UNKNOWN)
            return FALSE;
        if (slot->direction == MM_CALL_DIRECTION_UNKNOWN) {
            /* This firmware announces an incoming call with +ECPI message 0 alone, without
             * an +EAIC seed; accept it unless a recent announcement is being replayed. */
            if (!pecm30_voice_quiet (slot, now))
                return FALSE;
            slot->direction = MM_CALL_DIRECTION_INCOMING;
        } else if (slot->direction != MM_CALL_DIRECTION_INCOMING || now >= slot->seed_until)
            return FALSE;
        next = MM_CALL_STATE_RINGING_IN;
        break;
    case 2:
        if (slot->state != MM_CALL_STATE_DIALING)
            return FALSE;
        next = MM_CALL_STATE_RINGING_OUT;
        break;
    case 6:
        if (slot->state != MM_CALL_STATE_DIALING && slot->state != MM_CALL_STATE_RINGING_OUT &&
            slot->state != MM_CALL_STATE_RINGING_IN)
            return FALSE;
        next = MM_CALL_STATE_ACTIVE;
        break;
    case 131:
        if (slot->state != MM_CALL_STATE_ACTIVE)
            return FALSE;
        next = MM_CALL_STATE_HELD;
        break;
    case 132:
        if (slot->state != MM_CALL_STATE_HELD)
            return FALSE;
        next = MM_CALL_STATE_ACTIVE;
        break;
    default:
        return FALSE;
    }
    slot->seed_until = 0;
    slot->state = next;
    calls->revision++;
    if (count >= 7)
        pecm30_voice_number (fields[6], slot->number, sizeof (slot->number));
    if (hint && slot->direction == MM_CALL_DIRECTION_OUTGOING && slot->number[0] &&
        (message == 130 || message == 2 || message == 6)) {
        hint->index = id;
        g_strlcpy (hint->number, slot->number, sizeof (hint->number));
    }
    return TRUE;
}

static inline gboolean
pecm30_voice_event (Pecm30VoiceCalls *calls, guint64 epoch, const gchar *wire, gint64 now)
{
    return pecm30_voice_event_hint (calls, epoch, wire, now, NULL);
}

static inline void
pecm30_voice_merge (Pecm30VoiceCalls *calls, guint64 epoch, GList **list)
{
    gboolean active = FALSE;

    if (!epoch || calls->epoch != epoch)
        return;
    for (GList *entry = *list; entry; entry = entry->next) {
        const MMCallInfo *report = entry->data;
        Pecm30VoiceSlot *slot;

        if (report->state == MM_CALL_STATE_ACTIVE)
            active = TRUE;
        if (!report->index || report->index > G_N_ELEMENTS (calls->slots))
            continue;
        slot = &calls->slots[report->index - 1];
        if (slot->direction != MM_CALL_DIRECTION_UNKNOWN) {
            pecm30_voice_retire (slot, g_get_monotonic_time ());
            calls->revision++;
        }
    }
    for (guint index = 0; index < G_N_ELEMENTS (calls->slots); index++) {
        if (calls->slots[index].state == MM_CALL_STATE_ACTIVE)
            active = TRUE;
    }
    for (guint index = 0; index < G_N_ELEMENTS (calls->slots); index++) {
        Pecm30VoiceSlot *slot = &calls->slots[index];
        MMCallInfo *report;

        if (slot->state == MM_CALL_STATE_UNKNOWN)
            continue;
        report = g_slice_new0 (MMCallInfo);
        report->index = index + 1;
        report->direction = slot->direction;
        report->state = active && slot->state == MM_CALL_STATE_RINGING_IN ? MM_CALL_STATE_WAITING : slot->state;
        if (slot->number[0])
            report->number = g_strdup (slot->number);
        *list = g_list_append (*list, report);
    }
}

#endif

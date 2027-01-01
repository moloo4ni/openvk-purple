/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111-1301  USA
 */

#ifndef OPENVK_MESSAGES_H
#define OPENVK_MESSAGES_H

#include "format.h"
#include "openvk.h"

#include <libpurple/conversation.h>

/*
 * Suppression window of an own_random_ids tombstone, in seconds.  A
 * tombstone keeps the echo suppression of a send that ended in an
 * ambiguous outcome (the server may or may not have accepted it);
 * after this window the record dies, so it can never swallow an
 * unrelated message forever.
 *
 * The length is a LOCAL window chosen with the 48-hour TTL of the
 * openvk-im long-poll key in mind (src/transport/endpoints/messages/
 * send.go; src/repo/redis/longpoll.go, PushEvent/PushEphemeralEvent),
 * but that server TTL covers the key as a whole, not each event:
 *   - the long-poll event of a send is pushed the moment the message
 *     is created; per-user events are members of a Redis sorted set,
 *     and both push functions run the same pipeline: ZAdd, then
 *     ZRemRangeByRank(eventsKey, 0, -201) (only the latest 200
 *     events survive), then Expire(eventsKey, 48*time.Hour);
 *   - that Expire sets the TTL of the KEY and each new event resets
 *     it, so the 48 hours measure the key's total idleness: after 48
 *     hours without a single push the key dies as a whole.  It never
 *     measures the age of an individual event;
 *   - an event leaves the set either with the whole key or when newer
 *     events push it out of the latest 200, and nothing else limits
 *     it: a frequently refreshed key may keep an old event longer
 *     than 48 hours after its push, and the server gives no confirmed
 *     upper bound on the delivery delay of a single event;
 *   - a client whose ts has fallen behind the oldest retained event
 *     is answered failed:1 with the current ts, so it skips the
 *     events that fell out of the retention altogether;
 *   - the idempotency key rid:<sender>:<peer>:<random_id> lives 24
 *     hours (the "processing" marker 15 seconds).
 *
 * The trade is accepted on both ends of the window:
 *   - while a tombstone lives, an extremely rare unrelated message
 *     of the same peer that drew the same random_id (rand(1,
 *     2147483647), the same range this plugin draws its ids from)
 *     can be deduplicated by mistake;
 *   - once the window closes, a very late echo that outlived the
 *     local choice can still arrive and be displayed again as a
 *     duplicate once.
 *
 * Active sends (in flight or in their retry backoff) carry no
 * deadline and are never touched by this TTL, and the number of live
 * tombstones stays bounded by OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT.
 */
#define OPENVK_OWN_RANDOM_TOMBSTONE_TTL (48 * 3600)

/*
 * Ceiling for tombstones kept at once.  Ambiguous outcomes are rare
 * (every send behind a failing network), but a long offline burst must
 * not grow the table without bound either: past this many live
 * tombstones the earliest-deadline ones are dropped first.
 */
#define OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT 64

/*
 * Value of conn->own_random_ids, keyed by the decimal random_id of one
 * messages.send this plugin instance issued.  peer_id is the peer the
 * send went to (matches are per peer + random_id: a colliding random
 * value of another peer never suppressed anything).
 *
 * expires tells the two states apart:
 *   0           the send is still active (in flight or in its retry
 *               backoff, retries reuse the very same random_id) and
 *               must never expire -- its record is the only thing that
 *               drops a long-poll echo racing ahead of the response;
 *   a deadline  the send ended in an ambiguous terminal outcome; the
 *               record keeps suppressing a possible late echo until
 *               the deadline, then dies (lazily on lookup/every send).
 */
typedef struct {
    gint64 peer_id;
    time_t expires;
} OpenVkOwnRandomRecord;

void openvk_messages_init(OpenVkConnection *conn);
void openvk_messages_free(OpenVkConnection *conn);

void openvk_messages_conversation_created(PurpleConversation *conv,
                                         gpointer user_data);
void openvk_messages_conversation_deleted(PurpleConversation *conv,
                                         gpointer user_data);

int openvk_messages_send_im(OpenVkConnection *conn, const gchar *who,
                            const gchar *message);

int openvk_messages_send_chat(OpenVkConnection *conn, gint id,
                              const gchar *message);

void openvk_messages_receive_json(OpenVkConnection *conn, gint64 fallback_peer,
                                  cJSON *message);

void openvk_messages_receive_event(OpenVkConnection *conn, gint64 message_id,
                                   gint64 peer_id, gint64 from_id,
                                   gboolean out, time_t date,
                                   const gchar *text, cJSON *attachments);

void openvk_messages_load_history(OpenVkConnection *conn,
                                  PurpleConversation *conv);

void openvk_messages_mark_read(OpenVkConnection *conn, gint64 peer_id);

void openvk_messages_reset_peer(OpenVkConnection *conn, gint64 peer_id);

void openvk_messages_fetch_by_id(OpenVkConnection *conn, gint64 peer_id,
                                 gint64 message_id, gint64 from_id,
                                 gboolean out, time_t date,
                                 const gchar *text, cJSON *attachments);

gint64 openvk_messages_peer_from_name(const gchar *name);

gchar *openvk_messages_seen_key(gint64 peer_id, gint64 id);

/* Retain a matched in-flight chat echo until messages.send resolves. */
void openvk_messages_confirm_echo(OpenVkConnection *conn, gint64 peer_id,
                                   gint64 random_id, gint64 id, gint64 cmid,
                                   time_t date);

void openvk_messages_seen_add(OpenVkConnection *conn, gint64 peer_id,
                              gint64 id, gint64 cmid);

/* TRUE when the message was already displayed or already sent by this
 * plugin instance. */
gboolean openvk_messages_message_seen(OpenVkConnection *conn, gint64 peer_id,
                                       gint64 id, gint64 cmid);

/* TRUE when random_id is one of the random ids generated by a
 * messages.send of this plugin instance to the same peer. */
gboolean openvk_messages_own_send_random(OpenVkConnection *conn,
                                         gint64 peer_id, gint64 random_id);

#endif /* OPENVK_MESSAGES_H */

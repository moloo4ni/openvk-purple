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

#include "peers.h"

#include "conversations.h"
#include "diag.h"
#include "http.h"


#include <libpurple/blist.h>
#include <libpurple/buddyicon.h>
#include <libpurple/debug.h>
#include <libpurple/prpl.h>
#include <libpurple/server.h>

#include <string.h>

#define OPENVK_BUDDY_GROUP "OpenVK"
#define OPENVK_AVATAR_MAX_BYTES (512 * 1024)
#define OPENVK_AVATAR_MAX_ACTIVE 3
#define OPENVK_CHAT_AVATAR_HASH "openvk-avatar-sha256"
#define OPENVK_CHAT_AVATAR_URL "openvk-avatar-url"

static void openvk_peer_request_avatar(OpenVkConnection *conn,
                                       OpenVkPeer *peer);
static void openvk_peer_avatar_pump(OpenVkConnection *conn);

static void
openvk_peer_free(OpenVkPeer *peer)
{
	if (peer == NULL)
		return;

	g_free(peer->name);
	g_free(peer->alias);
	g_free(peer->photo_100);
	g_free(peer->photo_200);
	g_free(peer->avatar_url_active);
	g_free(peer);
}

static gchar *
openvk_peer_sanitize_alias(const gchar *raw)
{
	gchar *copy;
	gchar *read;
	gchar *write;
	gchar *end;

	if (raw == NULL)
		return NULL;

	copy = g_strdup(raw);
	g_strstrip(copy);

	if (*copy == '\0') {
		g_free(copy);
		return NULL;
	}

	if (!g_utf8_validate(copy, -1, NULL)) {
		g_free(copy);
		return NULL;
	}

	read = copy;
	write = copy;
	while (*read != '\0') {
		if ((guchar)*read < 0x20 || *read == 0x7f) {
			read++;
			continue;
		}
		*write++ = *read++;
	}
	*write = '\0';
	g_strstrip(copy);

	if (*copy == '\0') {
		g_free(copy);
		return NULL;
	}

	/* Keep aliases short without splitting a UTF-8 character. */
	if (g_utf8_strlen(copy, -1) > 80) {
		end = g_utf8_offset_to_pointer(copy, 80);
		*end = '\0';
	}

	return copy;
}

static void
openvk_peer_replace_string(gchar **field, const gchar *value)
{
	if (value == NULL || *value == '\0')
		return;

	if (*field != NULL && strcmp(*field, value) == 0)
		return;

	g_free(*field);
	*field = g_strdup(value);
}

static void
openvk_peer_apply_photos(OpenVkPeer *peer, cJSON *object)
{
	openvk_peer_replace_string(&peer->photo_100,
	                           openvk_json_get_string(object, "photo_100"));
	openvk_peer_replace_string(&peer->photo_200,
	                           openvk_json_get_string(object, "photo_200"));
}

static void
openvk_peer_apply_online(OpenVkPeer *peer, cJSON *object)
{
	gint64 online = openvk_json_get_int64(object, "online", -1);

	if (online < 0)
		return;

	peer->has_online = TRUE;
	peer->online = (online != 0);
}

static gchar *
openvk_peer_user_alias(cJSON *user, const gchar *fallback)
{
	const gchar *first = openvk_json_get_string(user, "first_name");
	const gchar *last = openvk_json_get_string(user, "last_name");
	const gchar *screen_name = openvk_json_get_string(user, "screen_name");
	GString *combined;
	gchar *alias;

	combined = g_string_new(NULL);
	if (first != NULL && *first != '\0')
		g_string_append(combined, first);
	if (last != NULL && *last != '\0') {
		if (combined->len > 0)
			g_string_append_c(combined, ' ');
		g_string_append(combined, last);
	}

	alias = openvk_peer_sanitize_alias(combined->str);
	g_string_free(combined, TRUE);

	if (alias == NULL && screen_name != NULL && *screen_name != '\0')
		alias = openvk_peer_sanitize_alias(screen_name);

	if (alias == NULL)
		alias = g_strdup(fallback);

	return alias;
}

static gchar *
openvk_peer_group_alias(cJSON *group, const gchar *fallback)
{
	const gchar *name = openvk_json_get_string(group, "name");
	const gchar *screen_name = openvk_json_get_string(group, "screen_name");
	gchar *alias;

	alias = openvk_peer_sanitize_alias(name);
	if (alias == NULL && screen_name != NULL && *screen_name != '\0')
		alias = openvk_peer_sanitize_alias(screen_name);
	if (alias == NULL)
		alias = g_strdup(fallback);

	return alias;
}

static OpenVkPeer *
openvk_peer_ensure(OpenVkConnection *conn, const gchar *name, gboolean is_group)
{
	OpenVkPeer *peer;

	if (conn == NULL || conn->peers == NULL || name == NULL || *name == '\0')
		return NULL;

	peer = g_hash_table_lookup(conn->peers, name);
	if (peer != NULL)
		return peer;

	peer = g_new0(OpenVkPeer, 1);
	peer->name = g_strdup(name);
	peer->is_group = is_group;
	g_hash_table_insert(conn->peers, g_strdup(name), peer);
	return peer;
}

static PurpleGroup *
openvk_peer_get_group(OpenVkConnection *conn)
{
	PurpleGroup *group;

	(void)conn;
	group = purple_find_group(OPENVK_BUDDY_GROUP);
	if (group != NULL)
		return group;

	group = purple_group_new(OPENVK_BUDDY_GROUP);
	purple_blist_add_group(group, NULL);
	return group;
}

static void
openvk_peer_set_status(OpenVkConnection *conn, OpenVkPeer *peer)
{
	if (conn == NULL || peer == NULL || !peer->has_online)
		return;

	purple_prpl_got_user_status(conn->account, peer->name,
	                            peer->online ? "available" : "offline",
	                            NULL);
}

void
openvk_peer_update_blist(OpenVkConnection *conn, OpenVkPeer *peer)
{
	PurpleBuddy *buddy;

	if (conn == NULL || peer == NULL || conn->account == NULL)
		return;

	buddy = purple_find_buddy(conn->account, peer->name);
	if (buddy == NULL)
		return;

	if (peer->alias != NULL && *peer->alias != '\0')
		serv_got_alias(conn->gc, peer->name, peer->alias);

	openvk_peer_set_status(conn, peer);
}

void
openvk_peer_show_buddy(OpenVkConnection *conn, OpenVkPeer *peer)
{
	PurpleBuddy *buddy;
	PurpleGroup *group;

	if (conn == NULL || peer == NULL)
		return;

	buddy = purple_find_buddy(conn->account, peer->name);
	if (buddy == NULL) {
		group = openvk_peer_get_group(conn);
		buddy = purple_buddy_new(conn->account, peer->name, NULL);
		purple_blist_add_buddy(buddy, NULL, group, NULL);
	}

	openvk_peer_update_blist(conn, peer);
	openvk_peer_request_avatar(conn, peer);
}

void
openvk_peer_set_online(OpenVkConnection *conn, OpenVkPeer *peer, gboolean online)
{
	if (conn == NULL || peer == NULL)
		return;

	peer->has_online = TRUE;
	peer->online = online;
	openvk_peer_update_blist(conn, peer);
}

void
openvk_peer_update_online_user(OpenVkConnection *conn, gint64 user_id,
                               gboolean online)
{
	OpenVkPeer *peer;
	PurpleBuddy *buddy;
	gchar *name;

	if (conn == NULL || user_id <= 0)
		return;

	name = openvk_peer_user_name(user_id);
	peer = openvk_peer_lookup(conn, name);
	if (peer != NULL) {
		openvk_peer_set_online(conn, peer, online);
		g_free(name);
		return;
	}

	buddy = purple_find_buddy(conn->account, name);
	if (buddy != NULL) {
		purple_prpl_got_user_status(conn->account, name,
		                            online ? "available" : "offline", NULL);
	}

	g_free(name);
}

gchar *
openvk_peer_user_name(gint64 user_id)
{
	if (user_id <= 0)
		return NULL;

	return g_strdup_printf("u%" G_GINT64_FORMAT, user_id);
}

gchar *
openvk_peer_group_name(gint64 group_id)
{
	if (group_id <= 0)
		return NULL;

	return g_strdup_printf("club%" G_GINT64_FORMAT, group_id);
}

gboolean
openvk_peer_name_parse(const gchar *name, gint64 *id, gboolean *is_group)
{
	const gchar *digits;
	gchar *end = NULL;
	gint64 value;
	gboolean group;

	if (name == NULL || *name == '\0')
		return FALSE;

	if (g_ascii_strncasecmp(name, "club", 4) == 0) {
		group = TRUE;
		digits = name + 4;
	} else if (g_ascii_strncasecmp(name, "u", 1) == 0) {
		group = FALSE;
		digits = name + 1;
	} else {
		return FALSE;
	}

	if (*digits == '\0')
		return FALSE;

	value = g_ascii_strtoll(digits, &end, 10);
	if (end == digits || *end != '\0' || value <= 0)
		return FALSE;

	if (id != NULL)
		*id = value;
	if (is_group != NULL)
		*is_group = group;
	return TRUE;
}

OpenVkPeer *
openvk_peer_lookup(OpenVkConnection *conn, const gchar *name)
{
	if (conn == NULL || conn->peers == NULL || name == NULL)
		return NULL;

	return g_hash_table_lookup(conn->peers, name);
}

OpenVkPeer *
openvk_peer_ensure_user(OpenVkConnection *conn, gint64 user_id)
{
	OpenVkPeer *peer;
	gchar *name;

	if (user_id <= 0)
		return NULL;

	name = openvk_peer_user_name(user_id);
	peer = openvk_peer_ensure(conn, name, FALSE);
	g_free(name);
	return peer;
}

OpenVkPeer *
openvk_peer_ensure_group(OpenVkConnection *conn, gint64 group_id)
{
	OpenVkPeer *peer;
	gchar *name;

	if (group_id < 0)
		group_id = -group_id;
	if (group_id <= 0)
		return NULL;

	name = openvk_peer_group_name(group_id);
	peer = openvk_peer_ensure(conn, name, TRUE);
	g_free(name);
	return peer;
}

OpenVkPeer *
openvk_peer_cache_user(OpenVkConnection *conn, cJSON *user)
{
	OpenVkPeer *peer;
	gint64 id;
	gchar *name;
	gchar *alias;

	if (conn == NULL || user == NULL)
		return NULL;

	id = openvk_json_get_int64(user, "id", 0);
	if (id <= 0)
		return NULL;

	name = openvk_peer_user_name(id);
	peer = openvk_peer_ensure(conn, name, FALSE);
	if (peer == NULL) {
		g_free(name);
		return NULL;
	}

	alias = openvk_peer_user_alias(user, name);
	g_free(peer->alias);
	peer->alias = alias;

	openvk_peer_apply_photos(peer, user);
	openvk_peer_apply_online(peer, user);
	openvk_peer_update_blist(conn, peer);

	g_free(name);
	return peer;
}

OpenVkPeer *
openvk_peer_cache_group(OpenVkConnection *conn, cJSON *group)
{
	OpenVkPeer *peer;
	gint64 id;
	gchar *name;
	gchar *alias;

	if (conn == NULL || group == NULL)
		return NULL;

	id = openvk_json_get_int64(group, "id", 0);
	if (id < 0)
		id = -id;
	if (id <= 0)
		return NULL;

	name = openvk_peer_group_name(id);
	peer = openvk_peer_ensure(conn, name, TRUE);
	if (peer == NULL) {
		g_free(name);
		return NULL;
	}

	alias = openvk_peer_group_alias(group, name);
	g_free(peer->alias);
	peer->alias = alias;

	openvk_peer_apply_photos(peer, group);
	openvk_peer_update_blist(conn, peer);

	g_free(name);
	return peer;
}

const gchar *
openvk_peer_get_alias(OpenVkPeer *peer)
{
	if (peer == NULL)
		return NULL;
	return (peer->alias != NULL && *peer->alias != '\0') ? peer->alias
	                                                     : peer->name;
}

static gchar *
openvk_peer_avatar_url(OpenVkConnection *conn, OpenVkPeer *peer)
{
	const gchar *raw;
	const gchar *scheme;

	if (conn == NULL || peer == NULL)
		return NULL;

	raw = (peer->photo_100 != NULL && *peer->photo_100 != '\0')
	          ? peer->photo_100
	          : peer->photo_200;
	if (raw == NULL || *raw == '\0')
		return NULL;

	if (strpbrk(raw, " \t\r\n") != NULL)
		return NULL;

	if (g_ascii_strncasecmp(raw, "https://", 8) == 0 ||
	    g_ascii_strncasecmp(raw, "http://", 7) == 0)
		return g_strdup(raw);

	if (raw[0] == '/' && raw[1] == '/') {
		if (conn->api_base != NULL &&
		    g_ascii_strncasecmp(conn->api_base, "http://", 7) == 0)
			scheme = "http:";
		else
			scheme = "https:";
		return g_strdup_printf("%s%s", scheme, raw);
	}

	return NULL;
}

/* Find by account and numeric component, never keep a PurpleChat across HTTP. */
static PurpleBlistNode *
openvk_peer_chat_node(OpenVkConnection *conn, OpenVkPeer *peer)
{
	return (PurpleBlistNode *)openvk_find_blist_chat(conn->account, peer->name);
}

static void
openvk_peer_chat_forget_icon(PurpleBlistNode *node)
{
	purple_blist_node_remove_setting(node, OPENVK_CHAT_AVATAR_HASH);
	purple_blist_node_remove_setting(node, OPENVK_CHAT_AVATAR_URL);
}

/* Hash the actual cached bytes, including after a restart or a local change. */
static gboolean
openvk_peer_chat_owns_icon(PurpleBlistNode *node, gboolean *has_icon)
{
	PurpleStoredImage *image = purple_buddy_icons_node_find_custom_icon(node);
	const gchar *saved = purple_blist_node_get_string(node, OPENVK_CHAT_AVATAR_HASH);
	gchar *hash = NULL;
	gboolean owned;

	*has_icon = image != NULL || purple_buddy_icons_node_has_custom_icon(node);
	if (image != NULL)
		hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
		    purple_imgstore_get_data(image), purple_imgstore_get_size(image));
	owned = saved != NULL && hash != NULL && strcmp(saved, hash) == 0;
	g_free(hash);
	if (image != NULL)
		purple_imgstore_unref(image);
	if (!owned)
		openvk_peer_chat_forget_icon(node);
	return owned;
}

static gboolean
openvk_peer_chat_can_download(OpenVkConnection *conn, OpenVkPeer *peer,
                               const gchar *url)
{
	PurpleBlistNode *node = openvk_peer_chat_node(conn, peer);
	gboolean has_icon;
	gboolean owned;

	if (node == NULL)
		return FALSE;
	owned = openvk_peer_chat_owns_icon(node, &has_icon);
	if (has_icon && !owned)
		return FALSE;
	return !(owned && g_strcmp0(url, purple_blist_node_get_string(
	    node, OPENVK_CHAT_AVATAR_URL)) == 0);
}

void
openvk_peer_cache_chat_photo(OpenVkConnection *conn, gint64 chat_id,
                             cJSON *settings, gboolean complete)
{
	OpenVkPeer *peer;
	PurpleBlistNode *node;
	cJSON *photo;
	cJSON *small;
	cJSON *large;
	const gchar *url;
	gchar *name;

	if (conn == NULL || conn->closing || chat_id <= 0 || chat_id > G_MAXINT)
		return;
	photo = cJSON_GetObjectItemCaseSensitive(settings, "photo");
	small = cJSON_GetObjectItemCaseSensitive(settings, "photo_100");
	large = cJSON_GetObjectItemCaseSensitive(settings, "photo_200");
	if (small == NULL)
		small = cJSON_GetObjectItemCaseSensitive(photo, "photo_100");
	if (large == NULL)
		large = cJSON_GetObjectItemCaseSensitive(photo, "photo_200");
	if (!complete && photo == NULL && small == NULL && large == NULL)
		return;
	/* Malformed fields are not evidence that the server removed an icon. */
	if ((small != NULL && !cJSON_IsString(small) && !cJSON_IsNull(small)) ||
	    (large != NULL && !cJSON_IsString(large) && !cJSON_IsNull(large)) ||
	    (photo != NULL && !cJSON_IsObject(photo) && !cJSON_IsNull(photo)))
		return;
	url = cJSON_IsString(small) && *small->valuestring != '\0' ? small->valuestring :
	      cJSON_IsString(large) && *large->valuestring != '\0' ? large->valuestring : NULL;
	if (!complete && cJSON_IsObject(photo) && small == NULL && large == NULL)
		return;

	name = g_strdup_printf("#chat%" G_GINT64_FORMAT, chat_id);
	peer = openvk_peer_ensure(conn, name, FALSE);
	g_free(name);
	if (peer == NULL)
		return;
	peer->chat_id = chat_id;
	if (g_strcmp0(peer->photo_100, url) != 0) {
		g_free(peer->photo_100);
		peer->photo_100 = g_strdup(url);
		peer->avatar_done = FALSE;
	}
	if (url != NULL) {
		openvk_peer_request_avatar(conn, peer);
		return;
	}
	node = openvk_peer_chat_node(conn, peer);
	if (node != NULL) {
		gboolean has_icon;
		if (openvk_peer_chat_owns_icon(node, &has_icon))
			purple_buddy_icons_node_set_custom_icon(node, NULL, 0);
		openvk_peer_chat_forget_icon(node);
	}
}

static gboolean
openvk_peer_is_image(const gchar *body, gsize len)
{
	const guchar *data = (const guchar *)body;

	if (body == NULL || len < 8)
		return FALSE;

	if (data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff)
		return TRUE;

	if (data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4e &&
	    data[3] == 0x47 && data[4] == 0x0d && data[5] == 0x0a &&
	    data[6] == 0x1a && data[7] == 0x0a)
		return TRUE;

	if (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)
		return TRUE;

	return FALSE;
}

static void
openvk_peer_avatar_cb(OpenVkConnection *conn, const gchar *body,
                      gsize body_len, const gchar *error, gpointer user_data)
{
	OpenVkPeer *peer = user_data;
	const gchar *checksum;
	gchar *url;

	if (conn == NULL || peer == NULL || conn->closing)
		return;

	if (conn->avatar_active > 0)
		conn->avatar_active--;
	peer->avatar_active = FALSE;
	peer->avatar_done = TRUE;
	url = openvk_peer_avatar_url(conn, peer);
	if (peer->chat_id > 0 && g_strcmp0(url, peer->avatar_url_active) != 0) {
		peer->avatar_done = FALSE;
		g_free(url);
		openvk_peer_request_avatar(conn, peer);
		openvk_peer_avatar_pump(conn);
		return;
	}
	g_free(url);

	if (error != NULL) {
		purple_debug_warning(
		    OPENVK_DEBUG_CATEGORY,
		    "avatar: download failed for %s (network error): %s\n",
		    peer->name, error);
		openvk_peer_avatar_pump(conn);
		return;
	}

	if (body == NULL || body_len == 0 || body_len > OPENVK_AVATAR_MAX_BYTES ||
	    !openvk_peer_is_image(body, body_len)) {
		purple_debug_warning(OPENVK_DEBUG_CATEGORY,
		                  "avatar: response rejected for %s\n", peer->name);
		openvk_peer_avatar_pump(conn);
		return;
	}

	checksum = (peer->photo_100 != NULL && *peer->photo_100 != '\0')
	               ? peer->photo_100
	               : peer->photo_200;
	if (peer->chat_id > 0) {
		PurpleBlistNode *node;
		gchar *hash;

		if (!openvk_account_get_download_avatars(conn->account) ||
		    !openvk_peer_chat_can_download(conn, peer, peer->avatar_url_active)) {
			openvk_peer_avatar_pump(conn);
			return;
		}
		node = openvk_peer_chat_node(conn, peer);
		hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
		                                  (const guchar *)body, body_len);
		/* libpurple owns this copy; the HTTP response remains borrowed. */
		if (purple_buddy_icons_node_set_custom_icon(node, g_memdup(body, body_len),
		                                            body_len) != NULL) {
			purple_blist_node_set_string(node, OPENVK_CHAT_AVATAR_HASH, hash);
			purple_blist_node_set_string(node, OPENVK_CHAT_AVATAR_URL,
			                             peer->avatar_url_active);
		}
		g_free(hash);
	} else {
		purple_buddy_icons_set_for_user(conn->account, peer->name,
		                                g_memdup(body, body_len), body_len,
		                                checksum);
	}

	openvk_debug_verbose(conn, "avatar: updated for %s\n", peer->name);
	openvk_peer_avatar_pump(conn);
}

static void
openvk_peer_avatar_pump(OpenVkConnection *conn)
{
	OpenVkPeer *peer;
	gchar *url;
	GError *error = NULL;

	if (conn == NULL || conn->avatar_queue == NULL || conn->closing)
		return;

	while (conn->avatar_active < OPENVK_AVATAR_MAX_ACTIVE &&
	       !g_queue_is_empty(conn->avatar_queue)) {
		peer = g_queue_pop_head(conn->avatar_queue);
		peer->avatar_queued = FALSE;

		if (peer->avatar_done || peer->avatar_active)
			continue;

		url = openvk_peer_avatar_url(conn, peer);
		if (url == NULL || !openvk_account_get_download_avatars(conn->account) ||
		    (peer->chat_id > 0 && !openvk_peer_chat_can_download(conn, peer, url))) {
			g_free(url);
			continue;
		}

		g_free(peer->avatar_url_active);
		peer->avatar_url_active = g_strdup(url);
		peer->avatar_active = TRUE;
		conn->avatar_active++;

		if (!(peer->chat_id > 0
		          ? openvk_http_get_image(conn, url, OPENVK_HTTP_TIMEOUT_SECONDS,
		                                   openvk_peer_avatar_cb, peer, &error)
		          : openvk_http_get(conn, url, "image/*", OPENVK_HTTP_TIMEOUT_SECONDS,
		                             openvk_peer_avatar_cb, peer, &error))) {
			peer->avatar_active = FALSE;
			peer->avatar_done = TRUE;
			if (conn->avatar_active > 0)
				conn->avatar_active--;
			purple_debug_warning(
			    OPENVK_DEBUG_CATEGORY,
			    "avatar: could not start download for %s (request "
			    "error): %s\n",
			    peer->name,
			    error != NULL ? error->message : "unknown error");
			g_clear_error(&error);
		}

		g_free(url);
	}
}

static void
openvk_peer_request_avatar(OpenVkConnection *conn, OpenVkPeer *peer)
{
	if (conn == NULL || peer == NULL || conn->avatar_queue == NULL)
		return;

	if (peer->chat_id > 0) {
		gchar *url = openvk_peer_avatar_url(conn, peer);
		gboolean download = openvk_peer_chat_can_download(conn, peer, url);
		g_free(url);
		if (!download)
			return;
		/* A failed chat download may retry on the next metadata refresh. */
		peer->avatar_done = FALSE;
	}

	if (conn->closing || !openvk_account_get_download_avatars(conn->account))
		return;

	if (peer->avatar_queued || peer->avatar_active || peer->avatar_done)
		return;

	if ((peer->photo_100 == NULL || *peer->photo_100 == '\0') &&
	    (peer->photo_200 == NULL || *peer->photo_200 == '\0'))
		return;

	peer->avatar_queued = TRUE;
	g_queue_push_tail(conn->avatar_queue, peer);
	openvk_peer_avatar_pump(conn);
}

void
openvk_peers_init(OpenVkConnection *conn)
{
	if (conn == NULL)
		return;

	conn->peers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                    (GDestroyNotify)openvk_peer_free);
	conn->avatar_queue = g_queue_new();
	conn->avatar_active = 0;
}

void
openvk_peers_free(OpenVkConnection *conn)
{
	if (conn == NULL)
		return;

	if (conn->avatar_queue != NULL) {
		g_queue_free(conn->avatar_queue);
		conn->avatar_queue = NULL;
	}

	if (conn->peers != NULL) {
		g_hash_table_destroy(conn->peers);
		conn->peers = NULL;
	}

	conn->avatar_active = 0;
}

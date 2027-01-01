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

#include "api.h"

#include <libpurple/util.h>

#include <string.h>

#define OPENVK_API_MAX_URL 512

GQuark
openvk_api_error_quark(void)
{
	return g_quark_from_static_string("openvk-api-error");
}

void
openvk_api_append_encoded(GString *out, const gchar *value)
{
	const guchar *cursor;

	if (out == NULL)
		return;

	if (value == NULL)
		return;

	for (cursor = (const guchar *)value; *cursor != '\0'; cursor++) {
		if (g_ascii_isalnum((gchar)*cursor) || *cursor == '-' ||
		    *cursor == '.' || *cursor == '_' || *cursor == '~') {
			g_string_append_c(out, (gchar)*cursor);
		} else {
			g_string_append_printf(out, "%%%02X", *cursor);
		}
	}
}

static gboolean
openvk_api_authority_is_valid(const gchar *authority, const gchar *end)
{
	const gchar *cursor;
	const gchar *colon = NULL;
	gsize port_digits = 0;

	if (authority == NULL || end <= authority)
		return FALSE;

	for (cursor = authority; cursor < end; cursor++) {
		if (*cursor == ':') {
			if (colon != NULL)
				return FALSE;
			colon = cursor;
			continue;
		}

		if (colon == NULL) {
			if (!g_ascii_isalnum(*cursor) && *cursor != '.' &&
			    *cursor != '-')
				return FALSE;
		} else {
			if (!g_ascii_isdigit(*cursor))
				return FALSE;
			port_digits++;
		}
	}

	if (colon == authority || (colon != NULL && port_digits == 0) ||
	    port_digits > 5)
		return FALSE;

	return TRUE;
}

static gboolean
openvk_api_method_is_valid(const gchar *method)
{
	const gchar *cursor;

	if (method == NULL || *method == '\0')
		return FALSE;

	for (cursor = method; *cursor != '\0'; cursor++) {
		if (!g_ascii_isalnum(*cursor) && *cursor != '.' && *cursor != '_')
			return FALSE;
	}

	return TRUE;
}

static gchar *
openvk_api_method_url(OpenVkConnection *conn, const gchar *method)
{
	gchar *url;

	if (conn == NULL || conn->api_base == NULL ||
	    !openvk_api_version_is_valid(conn->api_version) ||
	    !openvk_api_method_is_valid(method))
		return NULL;

	url = g_strdup_printf("%s/method/%s", conn->api_base, method);

	if (url != NULL && strlen(url) > OPENVK_API_MAX_URL) {
		g_free(url);
		return NULL;
	}

	return url;
}

gboolean
openvk_api_version_is_valid(const gchar *version)
{
	const gchar *cursor;
	gboolean have_digit = FALSE;

	if (version == NULL || *version == '\0')
		return FALSE;

	for (cursor = version; *cursor != '\0'; cursor++) {
		if (g_ascii_isdigit(*cursor)) {
			have_digit = TRUE;
		} else if (*cursor == '.') {
			if (!have_digit)
				return FALSE;
			have_digit = FALSE;
		} else {
			return FALSE;
		}
	}

	return have_digit;
}

gboolean
openvk_api_base_normalize(const gchar *raw, gchar **out, GError **error)
{
	gchar *trimmed = NULL;
	gchar *candidate = NULL;
	gchar *host = NULL;
	gchar *path = NULL;
	gchar *scheme_end;
	gchar *authority;
	gchar *slash;
	gchar *at;
	gchar *result = NULL;
	gsize length;
	gsize scheme_length;
	gboolean https;
	gint port = 0;

	g_return_val_if_fail(out != NULL, FALSE);

	*out = NULL;

	if (raw == NULL || *raw == '\0') {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL is empty.");
		return FALSE;
	}

	trimmed = g_strdup(raw);
	g_strstrip(trimmed);

	if (*trimmed == '\0') {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL is empty.");
		g_free(trimmed);
		return FALSE;
	}

	if (strpbrk(trimmed, " \t\r\n") != NULL) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL contains whitespace.");
		g_free(trimmed);
		return FALSE;
	}

	if (strstr(trimmed, "://") == NULL) {
		candidate = g_strdup_printf("https://%s", trimmed);
	} else {
		candidate = g_strdup(trimmed);
	}
	g_free(trimmed);

	https = (g_ascii_strncasecmp(candidate, "https://", 8) == 0);
	if (!https && g_ascii_strncasecmp(candidate, "http://", 7) != 0) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL must use http:// or https://.");
		g_free(candidate);
		return FALSE;
	}

	/* Keep the URL canonical even when the scheme was typed in uppercase. */
	if (https)
		memcpy(candidate, "https://", 8);
	else
		memcpy(candidate, "http://", 7);

	if (strchr(candidate, '?') != NULL || strchr(candidate, '#') != NULL) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL must not contain a query or fragment.");
		g_free(candidate);
		return FALSE;
	}

	scheme_length = https ? 8 : 7;
	scheme_end = strstr(candidate, "://");
	authority = scheme_end + 3;
	slash = strchr(authority, '/');
	at = strchr(authority, '@');

	if (at != NULL && (slash == NULL || at < slash)) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL must not contain a username or password.");
		g_free(candidate);
		return FALSE;
	}

	if (!openvk_api_authority_is_valid(
	        authority, slash != NULL ? slash : authority + strlen(authority))) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL contains an invalid host or port.");
		g_free(candidate);
		return FALSE;
	}

	length = strlen(candidate);
	while (length > scheme_length && candidate[length - 1] == '/')
		candidate[--length] = '\0';

	if (strlen(candidate) > 400) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL is too long.");
		g_free(candidate);
		return FALSE;
	}

	if (!purple_url_parse(candidate, &host, &port, &path, NULL, NULL) ||
	    host == NULL || *host == '\0' || port <= 0 || port > 65535) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "Could not parse the API base URL.");
		g_free(host);
		g_free(path);
		g_free(candidate);
		return FALSE;
	}

	if (strlen(host) >= 255 || (path != NULL && strlen(path) >= 255)) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The API base URL host or path is too long.");
		g_free(host);
		g_free(path);
		g_free(candidate);
		return FALSE;
	}

	result = g_strdup(candidate);
	*out = result;

	g_free(host);
	g_free(path);
	g_free(candidate);
	return TRUE;
}

static gboolean
openvk_api_host_is_loopback_ipv4(const gchar *host)
{
	const gchar *cursor;
	gint part;
	gint value;

	if (host == NULL || *host == '\0')
		return FALSE;

	cursor = host;
	for (part = 0; part < 4; part++) {
		if (!g_ascii_isdigit(*cursor))
			return FALSE;

		value = 0;
		while (g_ascii_isdigit(*cursor)) {
			value = value * 10 + (*cursor - '0');
			if (value > 255)
				return FALSE;
			cursor++;
		}

		if (part == 0 && value != 127)
			return FALSE;

		if (part < 3) {
			if (*cursor != '.')
				return FALSE;
			cursor++;
		} else if (*cursor != '\0') {
			return FALSE;
		}
	}

	return TRUE;
}

static gboolean
openvk_api_host_is_localhost(const gchar *host)
{
	gsize length;

	if (host == NULL)
		return FALSE;

	if (g_ascii_strcasecmp(host, "localhost") == 0)
		return TRUE;

	length = strlen(host);
	return length > 10 &&
	       g_ascii_strcasecmp(host + length - 10, ".localhost") == 0;
}

gboolean
openvk_api_base_is_local(const gchar *base)
{
	gchar *host = NULL;
	gboolean local;
	gint port = 0;

	if (base == NULL)
		return FALSE;

	if (!purple_url_parse(base, &host, &port, NULL, NULL, NULL) ||
	    host == NULL)
		return FALSE;

	local = openvk_api_host_is_localhost(host) ||
	        openvk_api_host_is_loopback_ipv4(host);

	g_free(host);
	return local;
}

gboolean
openvk_api_append_pair(GString *form, const gchar *key, const gchar *value)
{
	if (form == NULL || key == NULL)
		return FALSE;

	if (form->len > 0)
		g_string_append_c(form, '&');

	g_string_append(form, key);
	g_string_append_c(form, '=');
	openvk_api_append_encoded(form, value);
	return TRUE;
}

gboolean
openvk_api_token_request(OpenVkConnection *conn, const gchar *username,
                         const gchar *password, const gchar *code,
                         OpenVkHttpCallback callback, gpointer user_data,
                         GError **error)
{
	GString *form;
	gchar *url;
	const gchar *client_name;
	gboolean result;

	g_return_val_if_fail(conn != NULL, FALSE);

	if (username == NULL || *username == '\0') {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The OpenVK login is empty.");
		return FALSE;
	}

	if (password == NULL || *password == '\0') {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The OpenVK password or access token is empty.");
		return FALSE;
	}

	if (conn->api_base == NULL || *conn->api_base == '\0' ||
	    !openvk_api_version_is_valid(conn->api_version)) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The OpenVK API settings are incomplete.");
		return FALSE;
	}

	url = g_strdup_printf("%s/token", conn->api_base);
	form = g_string_new(NULL);

	openvk_api_append_pair(form, "grant_type", "password");
	openvk_api_append_pair(form, "username", username);
	openvk_api_append_pair(form, "password", password);

	client_name = openvk_account_get_client_name(conn->account);
	openvk_api_append_pair(form, "client_name", client_name);
	openvk_api_append_pair(form, "v", conn->api_version);

	if (code != NULL && *code != '\0')
		openvk_api_append_pair(form, "code", code);

	result = openvk_http_post(conn, url, form->str, NULL,
	                          OPENVK_HTTP_TIMEOUT_SECONDS, callback, user_data,
	                          error);

	g_string_free(form, TRUE);
	g_free(url);
	return result;
}

gboolean
openvk_api_method_request(OpenVkConnection *conn, const gchar *method,
                          const gchar *query, OpenVkHttpCallback callback,
                          gpointer user_data, GError **error)
{
	gchar *url;
	GString *form;
	gboolean result;

	g_return_val_if_fail(conn != NULL, FALSE);

	if (conn->token == NULL || *conn->token == '\0') {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "The OpenVK access token is empty.");
		return FALSE;
	}

	url = openvk_api_method_url(conn, method);
	if (url == NULL) {
		g_set_error(error, OPENVK_API_ERROR, 0,
		            "Could not build the OpenVK API request URL.");
		return FALSE;
	}

	form = g_string_new(NULL);
	openvk_api_append_pair(form, "v", conn->api_version);
	if (query != NULL && *query != '\0') {
		g_string_append_c(form, '&');
		g_string_append(form, query);
	}
	result = openvk_http_post(conn, url, form->str, conn->token,
	                          OPENVK_HTTP_TIMEOUT_SECONDS, callback, user_data,
	                          error);

	g_string_free(form, TRUE);
	g_free(url);
	return result;
}

gboolean
openvk_api_users_get(OpenVkConnection *conn, OpenVkHttpCallback callback,
                     gpointer user_data, GError **error)
{
	GString *query;
	gboolean result;

	query = g_string_new(NULL);
	openvk_api_append_pair(query, "fields",
	                       "photo_100,photo_200,screen_name,online");

	result = openvk_api_method_request(conn, "users.get", query->str,
	                                   callback, user_data, error);

	g_string_free(query, TRUE);
	return result;
}

gboolean
openvk_api_messages_send(OpenVkConnection *conn, gint64 peer_id,
                         const gchar *message, gint64 random_id,
                         OpenVkHttpCallback callback, gpointer user_data,
                         GError **error)
{
    GString *query;
    gchar peer[64];
    gchar rid[64];
    gboolean result;

    g_snprintf(peer, sizeof(peer), "%" G_GINT64_FORMAT, peer_id);
    g_snprintf(rid, sizeof(rid), "%" G_GINT64_FORMAT, random_id);

    query = g_string_new(NULL);
    openvk_api_append_pair(query, "peer_id", peer);
    openvk_api_append_pair(query, "message",
                          message != NULL ? message : "");
    openvk_api_append_pair(query, "random_id", rid);

    result = openvk_api_method_request(conn, "messages.send", query->str,
                                      callback, user_data, error);
    g_string_free(query, TRUE);
    return result;
}

gboolean
openvk_api_messages_get_history(OpenVkConnection *conn, gint64 peer_id,
                                gint count, gint64 start_message_id, gint rev,
                                gboolean extended, const gchar *fields,
                                OpenVkHttpCallback callback,
                                gpointer user_data, GError **error)
{
    GString *query;
    gchar peer[64];
    gchar cnt[32];
    gchar start[64];
    gchar revision[16];
    gboolean result;

    g_snprintf(peer, sizeof(peer), "%" G_GINT64_FORMAT, peer_id);
    g_snprintf(cnt, sizeof(cnt), "%d", count);
    g_snprintf(start, sizeof(start), "%" G_GINT64_FORMAT, start_message_id);
    g_snprintf(revision, sizeof(revision), "%d", rev);

    query = g_string_new(NULL);
    openvk_api_append_pair(query, "peer_id", peer);
    openvk_api_append_pair(query, "count", cnt);
    openvk_api_append_pair(query, "rev", revision);
    openvk_api_append_pair(query, "extended", extended ? "1" : "0");
    if (fields != NULL && *fields != '\0')
        openvk_api_append_pair(query, "fields", fields);
    if (start_message_id > 0)
        openvk_api_append_pair(query, "start_message_id", start);

    result = openvk_api_method_request(conn, "messages.getHistory", query->str,
                                      callback, user_data, error);
    g_string_free(query, TRUE);
    return result;
}

gboolean
openvk_api_messages_get_by_id(OpenVkConnection *conn, const gchar *message_ids,
                              gboolean extended, const gchar *fields,
                              OpenVkHttpCallback callback,
                              gpointer user_data, GError **error)
{
    GString *query;
    gboolean result;

    if (message_ids == NULL || *message_ids == '\0')
        return FALSE;

    query = g_string_new(NULL);
    openvk_api_append_pair(query, "message_ids", message_ids);
    openvk_api_append_pair(query, "extended", extended ? "1" : "0");
    if (fields != NULL && *fields != '\0')
        openvk_api_append_pair(query, "fields", fields);

    result = openvk_api_method_request(conn, "messages.getById", query->str,
                                      callback, user_data, error);
    g_string_free(query, TRUE);
    return result;
}

gboolean
openvk_api_messages_mark_as_read(OpenVkConnection *conn, gint64 peer_id,
                                 gint64 start_message_id,
                                 gboolean mark_conversation_as_read,
                                 OpenVkHttpCallback callback,
                                 gpointer user_data, GError **error)
{
    GString *query;
    gchar peer[64];
    gchar start[64];
    gboolean result;

    g_snprintf(peer, sizeof(peer), "%" G_GINT64_FORMAT, peer_id);
    g_snprintf(start, sizeof(start), "%" G_GINT64_FORMAT, start_message_id);

    query = g_string_new(NULL);
    openvk_api_append_pair(query, "peer_id", peer);
    openvk_api_append_pair(query, "mark_conversation_as_read",
                          mark_conversation_as_read ? "1" : "0");
    if (start_message_id > 0)
        openvk_api_append_pair(query, "start_message_id", start);

    result = openvk_api_method_request(conn, "messages.markAsRead", query->str,
                                      callback, user_data, error);
    g_string_free(query, TRUE);
    return result;
}


gboolean
openvk_api_chat_get_conversation_members(OpenVkConnection *conn, gint64 peer_id,
                                         gboolean extended,
                                         OpenVkHttpCallback callback,
                                         gpointer user_data, GError **error)
{
    GString *query;
    gchar peer[64];
    gboolean result;

    g_snprintf(peer, sizeof(peer), "%" G_GINT64_FORMAT, peer_id);

    query = g_string_new(NULL);
    openvk_api_append_pair(query, "peer_id", peer);
    openvk_api_append_pair(query, "extended", extended ? "1" : "0");

    result = openvk_api_method_request(conn, "messages.getConversationMembers",
                                      query->str, callback, user_data, error);
    g_string_free(query, TRUE);
    return result;
}


gboolean
openvk_api_chat_remove_user(OpenVkConnection *conn, gint64 chat_id,
                            gint64 user_id, OpenVkHttpCallback callback,
                            gpointer user_data, GError **error)
{
    GString *query;
    gchar chat[64];
    gchar user[64];
    gboolean result;

    g_snprintf(chat, sizeof(chat), "%" G_GINT64_FORMAT, chat_id);
    g_snprintf(user, sizeof(user), "%" G_GINT64_FORMAT, user_id);

    query = g_string_new(NULL);
    openvk_api_append_pair(query, "chat_id", chat);
    openvk_api_append_pair(query, "user_id", user);

    result = openvk_api_method_request(conn, "messages.removeChatUser",
                                      query->str, callback, user_data, error);
    g_string_free(query, TRUE);
    return result;
}

gboolean
openvk_api_chat_add_user(OpenVkConnection *conn, gint64 chat_id, gint64 user_id,
                         OpenVkHttpCallback callback, gpointer user_data,
                         GError **error)
{
    GString *query;
    gchar chat[64];
    gchar user[64];
    gboolean result;

    g_snprintf(chat, sizeof(chat), "%" G_GINT64_FORMAT, chat_id);
    g_snprintf(user, sizeof(user), "%" G_GINT64_FORMAT, user_id);

    query = g_string_new(NULL);
    openvk_api_append_pair(query, "chat_id", chat);
    openvk_api_append_pair(query, "user_id", user);

    result = openvk_api_method_request(conn, "messages.addChatUser", query->str,
                                      callback, user_data, error);
    g_string_free(query, TRUE);
    return result;
}

gboolean
openvk_api_chat_edit_title(OpenVkConnection *conn, gint64 chat_id,
                           const gchar *title, OpenVkHttpCallback callback,
                           gpointer user_data, GError **error)
{
    GString *query;
    gchar chat[64];
    gboolean result;

    g_snprintf(chat, sizeof(chat), "%" G_GINT64_FORMAT, chat_id);

    query = g_string_new(NULL);
    openvk_api_append_pair(query, "chat_id", chat);
    openvk_api_append_pair(query, "title", title != NULL ? title : "");

    result = openvk_api_method_request(conn, "messages.editChat", query->str,
                                      callback, user_data, error);
    g_string_free(query, TRUE);
    return result;
}

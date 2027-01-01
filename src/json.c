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

#include "json.h"

#include <string.h>

cJSON *
openvk_json_parse(const char *body, gsize len)
{
	const gchar *end = NULL;
	cJSON *root;
	const gchar *cursor;

	if (body == NULL || len == 0 || len > OPENVK_JSON_MAX_SIZE)
		return NULL;

	root = cJSON_ParseWithLengthOpts(body, (size_t)len, &end, FALSE);
	if (root == NULL)
		return NULL;

	if (end == NULL) {
		cJSON_Delete(root);
		return NULL;
	}

	cursor = end;
	while (cursor < body + len && g_ascii_isspace(*cursor))
		cursor++;

	if (cursor != body + len) {
		cJSON_Delete(root);
		return NULL;
	}

	return root;
}

static gint
openvk_json_int_from_item(cJSON *item, gint fallback)
{
	gint64 value;

	if (item == NULL)
		return fallback;

	if (cJSON_IsNumber(item))
		return (gint)item->valuedouble;

	if (cJSON_IsString(item) && item->valuestring != NULL) {
		value = g_ascii_strtoll(item->valuestring, NULL, 10);
		if (value < G_MININT || value > G_MAXINT)
			return fallback;
		return (gint)value;
	}

	return fallback;
}

gboolean
openvk_json_check_error(cJSON *root, gint *code, gchar **message,
                        gboolean *needs_validation)
{
	cJSON *error;
	cJSON *error_code;
	cJSON *error_msg;

	if (code != NULL)
		*code = 0;
	if (message != NULL)
		*message = NULL;
	if (needs_validation != NULL)
		*needs_validation = FALSE;

	if (!cJSON_IsObject(root))
		return FALSE;

	error = cJSON_GetObjectItemCaseSensitive(root, "error");
	if (error != NULL) {
		if (cJSON_IsString(error) && error->valuestring != NULL) {
			if (g_strcmp0(error->valuestring, "need_validation") == 0 &&
			    needs_validation != NULL)
				*needs_validation = TRUE;

			error_code = cJSON_GetObjectItemCaseSensitive(root,
			                                             "error_code");
			if (code != NULL)
				*code = openvk_json_int_from_item(error_code, 0);

			if (message != NULL)
				*message = g_strdup(error->valuestring);
			return TRUE;
		}

		if (cJSON_IsObject(error)) {
			error_code = cJSON_GetObjectItemCaseSensitive(error,
			                                             "error_code");
			error_msg = cJSON_GetObjectItemCaseSensitive(error,
			                                            "error_msg");

			if (code != NULL)
				*code = openvk_json_int_from_item(error_code, 0);

			if (message != NULL && cJSON_IsString(error_msg) &&
			    error_msg->valuestring != NULL)
				*message = g_strdup(error_msg->valuestring);

			return TRUE;
		}
	}

	/*
	 * Some OpenVK/VK compatibility modes return the error fields directly
	 * at the top level instead of wrapping them in an "error" object.
	 */
	if (cJSON_GetObjectItemCaseSensitive(root, "response") == NULL) {
		error_code = cJSON_GetObjectItemCaseSensitive(root, "error_code");
		error_msg = cJSON_GetObjectItemCaseSensitive(root, "error_msg");

		if (error_code != NULL || error_msg != NULL) {
			if (code != NULL)
				*code = openvk_json_int_from_item(error_code, 0);
			if (message != NULL && cJSON_IsString(error_msg) &&
			    error_msg->valuestring != NULL)
				*message = g_strdup(error_msg->valuestring);
			return TRUE;
		}
	}

	return FALSE;
}

cJSON *
openvk_json_get_response(cJSON *root)
{
	if (!cJSON_IsObject(root))
		return NULL;

	return cJSON_GetObjectItemCaseSensitive(root, "response");
}

const gchar *
openvk_json_get_string(cJSON *object, const gchar *key)
{
	cJSON *item;

	if (!cJSON_IsObject(object) || key == NULL)
		return NULL;

	item = cJSON_GetObjectItemCaseSensitive(object, key);
	if (!cJSON_IsString(item) || item->valuestring == NULL)
		return NULL;

	return item->valuestring;
}

gint64
openvk_json_get_int64(cJSON *object, const gchar *key, gint64 fallback)
{
	cJSON *item;

	if (!cJSON_IsObject(object) || key == NULL)
		return fallback;

	item = cJSON_GetObjectItemCaseSensitive(object, key);
	if (item == NULL)
		return fallback;

	if (cJSON_IsNumber(item))
		return (gint64)item->valuedouble;

	if (cJSON_IsTrue(item))
		return 1;
	if (cJSON_IsFalse(item))
		return 0;

	if (cJSON_IsString(item) && item->valuestring != NULL) {
		gchar *end = NULL;
		gint64 value = g_ascii_strtoll(item->valuestring, &end, 10);

		if (end != item->valuestring && end != NULL && *end == '\0')
			return value;
	}

	return fallback;
}

gboolean
openvk_json_is_html(const char *body, gsize len)
{
	gsize i = 0;

	if (body == NULL || len == 0)
		return FALSE;

	while (i < len && g_ascii_isspace(body[i]))
		i++;

	return (i < len && body[i] == '<');
}

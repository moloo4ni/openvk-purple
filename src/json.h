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

#ifndef OPENVK_JSON_H
#define OPENVK_JSON_H

#include <glib.h>

#include "cJSON.h"

/*
 * The single shared limit for API payloads.  Both the JSON parser
 * (openvk_json_parse) and the HTTP transport (src/http.c) use it, so no
 * response can be rejected by the transport while still being acceptable
 * for parsing.  libpurple's own default URL-fetch limit (512 KiB) is far
 * below this, which is why the HTTP transport has to pass its own bound
 * explicitly.
 */
#define OPENVK_JSON_MAX_SIZE ((gsize)8 * 1024 * 1024)

cJSON *openvk_json_parse(const char *body, gsize len);

/*
 * Detect both VK-style error envelopes:
 *
 *   {"error": {"error_code": 5, "error_msg": "..."}}
 *   {"error": "need_validation", ...}
 *
 * Also accepts a top-level error_code/error_msg pair for older API modes.
 * message is allocated and must be freed by the caller.
 */
gboolean openvk_json_check_error(cJSON *root, gint *code, gchar **message,
                                 gboolean *needs_validation);

cJSON *openvk_json_get_response(cJSON *root);
const gchar *openvk_json_get_string(cJSON *object, const gchar *key);
gint64 openvk_json_get_int64(cJSON *object, const gchar *key,
                             gint64 fallback);
gboolean openvk_json_is_html(const char *body, gsize len);

#endif /* OPENVK_JSON_H */

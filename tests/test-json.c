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

#include <glib.h>

#include <string.h>

#include "json.h"

static cJSON *
parse_text(const char *text)
{
	return openvk_json_parse(text, strlen(text));
}

static void
test_success_envelope(void)
{
	const char *text =
	    "{\"response\":[{\"id\":42,\"first_name\":\"Alice\"}]}";
	cJSON *root;
	cJSON *response;
	cJSON *profile;
	gint code = -1;
	gchar *message = (gchar *)0x1;
	gboolean needs_validation = TRUE;

	root = parse_text(text);
	g_assert(root != NULL);

	g_assert(!openvk_json_check_error(root, &code, &message,
	                                      &needs_validation));
	g_assert_cmpint(code, ==, 0);
	g_assert(message == NULL);
	g_assert(!needs_validation);

	response = openvk_json_get_response(root);
	g_assert(cJSON_IsArray(response));
	g_assert_cmpint(cJSON_GetArraySize(response), ==, 1);

	profile = cJSON_GetArrayItem(response, 0);
	g_assert(cJSON_IsObject(profile));
	g_assert_cmpint(openvk_json_get_int64(profile, "id", 0), ==, 42);
	g_assert_cmpstr(openvk_json_get_string(profile, "first_name"), ==,
	                "Alice");
	g_assert(openvk_json_get_string(profile, "missing") == NULL);

	cJSON_Delete(root);
}

static void
test_wrapped_error(void)
{
	const char *text =
	    "{\"error\":{\"error_code\":5,"
	    "\"error_msg\":\"User authorization failed\"}}";
	cJSON *root;
	gint code = 0;
	gchar *message = NULL;
	gboolean needs_validation = TRUE;

	root = parse_text(text);
	g_assert(root != NULL);
	g_assert(openvk_json_check_error(root, &code, &message,
	                                      &needs_validation));
	g_assert_cmpint(code, ==, 5);
	g_assert_cmpstr(message, ==, "User authorization failed");
	g_assert(!needs_validation);

	cJSON_Delete(root);
	g_free(message);
}

static void
test_validation_error(void)
{
	const char *text =
	    "{\"error\":\"need_validation\",\"validation_type\":\"2fa_app\"}";
	cJSON *root;
	gint code = 0;
	gchar *message = NULL;
	gboolean needs_validation = FALSE;

	root = parse_text(text);
	g_assert(root != NULL);
	g_assert(openvk_json_check_error(root, &code, &message,
	                                      &needs_validation));
	g_assert_cmpint(code, ==, 0);
	g_assert_cmpstr(message, ==, "need_validation");
	g_assert(needs_validation);

	cJSON_Delete(root);
	g_free(message);
}

static void
test_top_level_error(void)
{
	const char *text =
	    "{\"error_code\":0,\"error_msg\":\"IM Service is disabled\"}";
	cJSON *root;
	gint code = -1;
	gchar *message = NULL;
	gboolean needs_validation = TRUE;

	root = parse_text(text);
	g_assert(root != NULL);
	g_assert(openvk_json_check_error(root, &code, &message,
	                                      &needs_validation));
	g_assert_cmpint(code, ==, 0);
	g_assert_cmpstr(message, ==, "IM Service is disabled");
	g_assert(!needs_validation);

	cJSON_Delete(root);
	g_free(message);
}

static void
test_invalid_json(void)
{
	g_assert(parse_text("") == NULL);
	g_assert(parse_text("not json") == NULL);
	g_assert(parse_text("{\"response\":") == NULL);
	g_assert(parse_text("{\"response\":[]} trailing") == NULL);
}

static void
test_html_detection(void)
{
	g_assert(openvk_json_is_html("  <html><body>error</body></html>", 32));
	g_assert(!openvk_json_is_html("{\"response\":[]}", 15));
	g_assert(!openvk_json_is_html("", 0));
}

static void
test_number_helpers(void)
{
	const char *text =
	    "{\"number\":123,\"string\":\"456\",\"bad\":\"x\",\"float\":1.9,"
	    "\"yes\":true,\"no\":false}";
	cJSON *root;

	root = parse_text(text);
	g_assert(root != NULL);

	g_assert_cmpint(openvk_json_get_int64(root, "number", -1), ==, 123);
	g_assert_cmpint(openvk_json_get_int64(root, "string", -1), ==, 456);
	g_assert_cmpint(openvk_json_get_int64(root, "bad", -1), ==, -1);
	g_assert_cmpint(openvk_json_get_int64(root, "missing", -1), ==, -1);
	g_assert_cmpint(openvk_json_get_int64(root, "float", -1), ==, 1);
	g_assert_cmpint(openvk_json_get_int64(root, "yes", -1), ==, 1);
	g_assert_cmpint(openvk_json_get_int64(root, "no", -1), ==, 0);

	cJSON_Delete(root);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/json/success", test_success_envelope);
	g_test_add_func("/json/wrapped-error", test_wrapped_error);
	g_test_add_func("/json/validation-error", test_validation_error);
	g_test_add_func("/json/top-level-error", test_top_level_error);
	g_test_add_func("/json/invalid", test_invalid_json);
	g_test_add_func("/json/html", test_html_detection);
	g_test_add_func("/json/numbers", test_number_helpers);

	return g_test_run();
}

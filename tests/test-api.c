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

#include "api.h"

/*
 * These stubs let the test link against api.c without pulling in libpurple
 * account handling or a running request.  The tests below only call the URL
 * and version helpers.
 */
const char *
openvk_account_get_client_name(PurpleAccount *account)
{
	(void)account;
	return "openvk_purple_test";
}

gboolean
openvk_http_post(OpenVkConnection *conn, const char *url,
                 const char *form_body, const char *bearer_token,
                 guint timeout_seconds, OpenVkHttpCallback callback,
                 gpointer user_data, GError **error)
{
	(void)conn;
	(void)url;
	(void)form_body;
	(void)bearer_token;
	(void)timeout_seconds;
	(void)callback;
	(void)user_data;

	g_set_error(error, OPENVK_API_ERROR, 0, "not used by this test");
	return FALSE;
}

static void
assert_normalized(const char *input, const char *expected)
{
	gchar *actual = NULL;
	GError *error = NULL;

	g_assert(openvk_api_base_normalize(input, &actual, &error));
	g_assert(error == NULL);
	g_assert_cmpstr(actual, ==, expected);

	g_free(actual);
}

static void
assert_rejected(const char *input)
{
	gchar *actual = NULL;
	GError *error = NULL;

	if (openvk_api_base_normalize(input, &actual, &error)) {
		g_printerr("accepted invalid input: <%s> -> <%s>\n", input, actual);
		g_free(actual);
		g_clear_error(&error);
		g_assert(FALSE);
	}
	g_assert(actual == NULL);
	g_assert(error != NULL);

	g_clear_error(&error);
}

static void
test_base_normalization(void)
{
	assert_normalized("api.openvk.org", "https://api.openvk.org");
	assert_normalized("api.openvk.org/", "https://api.openvk.org");
	assert_normalized("api.openvk.org/api/", "https://api.openvk.org/api");
	assert_normalized("https://api.openvk.org/", "https://api.openvk.org");
	assert_normalized("https://api.openvk.org/api/",
	                  "https://api.openvk.org/api");
	assert_normalized("http://127.0.0.1:8080/", "http://127.0.0.1:8080");
	assert_normalized("HTTPS://api.openvk.org/", "https://api.openvk.org");
	assert_normalized("HTTP://127.0.0.1:8080/", "http://127.0.0.1:8080");
	assert_normalized("  https://api.openvk.org  ", "https://api.openvk.org");
}

static void
test_base_validation(void)
{
	assert_rejected("");
	assert_rejected("   ");
	assert_rejected("ftp://api.openvk.org");
	assert_rejected("https://user:pass@api.openvk.org");
	assert_rejected("https://api.openvk.org/?x=1");
	assert_rejected("https://api.openvk.org#fragment");
	assert_rejected("https://");
	assert_rejected("https://api.openvk.org:99999");
	assert_rejected("https://api.openvk.org:123456");
	assert_rejected("https://api.openvk.org:notaport");
	assert_rejected("https://api.openvk.org:");
	assert_rejected("api.openvk.org has spaces");
}

static void
test_api_version(void)
{
	g_assert(openvk_api_version_is_valid("5.131"));
	g_assert(openvk_api_version_is_valid("5"));
	g_assert(openvk_api_version_is_valid("5.9999"));
	g_assert(openvk_api_version_is_valid("10.1.2"));

	g_assert(!openvk_api_version_is_valid(""));
	g_assert(!openvk_api_version_is_valid(NULL));
	g_assert(!openvk_api_version_is_valid("5."));
	g_assert(!openvk_api_version_is_valid(".5"));
	g_assert(!openvk_api_version_is_valid("5..131"));
	g_assert(!openvk_api_version_is_valid("5.131a"));
	g_assert(!openvk_api_version_is_valid("5 131"));
}

static void
test_local_base(void)
{
	g_assert(openvk_api_base_is_local("http://127.0.0.1:8080"));
	g_assert(openvk_api_base_is_local("http://127.1.2.3"));
	g_assert(openvk_api_base_is_local("http://127.255.255.254"));
	g_assert(openvk_api_base_is_local("http://localhost:8080"));
	g_assert(openvk_api_base_is_local("http://foo.localhost"));
	g_assert(openvk_api_base_is_local("http://FOO.LOCALHOST"));

	g_assert(!openvk_api_base_is_local("https://api.openvk.org"));
	g_assert(!openvk_api_base_is_local("http://192.168.1.1:8080"));
	g_assert(!openvk_api_base_is_local("http://127.evil.com"));
	g_assert(!openvk_api_base_is_local("http://127.0.0.999"));
	g_assert(!openvk_api_base_is_local("http://evil.com/[::1]"));
	g_assert(!openvk_api_base_is_local(NULL));
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/api/base-normalization", test_base_normalization);
	g_test_add_func("/api/base-validation", test_base_validation);
	g_test_add_func("/api/version", test_api_version);
	g_test_add_func("/api/local-base", test_local_base);

	return g_test_run();
}

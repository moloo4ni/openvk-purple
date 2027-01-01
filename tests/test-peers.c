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

#include "peers.h"
#include "conversations.h"

/* Chat icon lookup is not used by these pure peer-name tests. */
PurpleChat *
openvk_find_blist_chat(PurpleAccount *account, const gchar *name)
{
	(void)account;
	(void)name;
	return NULL;
}

/* peers.c references this account option only when avatars are requested. */
gboolean
openvk_account_get_download_avatars(PurpleAccount *account)
{
	(void)account;
	return FALSE;
}

static void
test_parse_user(void)
{
	gint64 id = 0;
	gboolean is_group = TRUE;

	g_assert(openvk_peer_name_parse("u7", &id, &is_group));
	g_assert_cmpint(id, ==, 7);
	g_assert(!is_group);

	g_assert(openvk_peer_name_parse("U42", &id, &is_group));
	g_assert_cmpint(id, ==, 42);
	g_assert(!is_group);
}

static void
test_parse_group(void)
{
	gint64 id = 0;
	gboolean is_group = FALSE;

	g_assert(openvk_peer_name_parse("club456", &id, &is_group));
	g_assert_cmpint(id, ==, 456);
	g_assert(is_group);

	g_assert(openvk_peer_name_parse("CLUB1", &id, &is_group));
	g_assert_cmpint(id, ==, 1);
	g_assert(is_group);
}

static void
test_parse_rejects(void)
{
	gint64 id;
	gboolean is_group;

	g_assert(!openvk_peer_name_parse(NULL, &id, &is_group));
	g_assert(!openvk_peer_name_parse("", &id, &is_group));
	g_assert(!openvk_peer_name_parse("u", &id, &is_group));
	g_assert(!openvk_peer_name_parse("u0", &id, &is_group));
	g_assert(!openvk_peer_name_parse("u-1", &id, &is_group));
	g_assert(!openvk_peer_name_parse("u7x", &id, &is_group));
	g_assert(!openvk_peer_name_parse("club", &id, &is_group));
	g_assert(!openvk_peer_name_parse("club0", &id, &is_group));
	g_assert(!openvk_peer_name_parse("x7", &id, &is_group));
}

static void
test_names(void)
{
	gchar *name;

	name = openvk_peer_user_name(7);
	g_assert_cmpstr(name, ==, "u7");
	g_free(name);

	name = openvk_peer_group_name(456);
	g_assert_cmpstr(name, ==, "club456");
	g_free(name);

	g_assert(NULL == openvk_peer_user_name(0));
	g_assert(NULL == openvk_peer_group_name(-1));
}

static void
test_alias(void)
{
	OpenVkPeer peer = {0};

	peer.name = (gchar *)"u7";
	g_assert_cmpstr(openvk_peer_get_alias(&peer), ==, "u7");

	peer.alias = (gchar *)"Bob";
	g_assert_cmpstr(openvk_peer_get_alias(&peer), ==, "Bob");
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/peers/parse-user", test_parse_user);
	g_test_add_func("/peers/parse-group", test_parse_group);
	g_test_add_func("/peers/parse-rejects", test_parse_rejects);
	g_test_add_func("/peers/names", test_names);
	g_test_add_func("/peers/alias", test_alias);

	return g_test_run();
}

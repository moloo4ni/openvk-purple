/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <glib.h>

#include "conversations.h"
#include "json.h"
#include "longpoll.h"
#include "messages.h"

#include <string.h>

const char *
openvk_account_get_client_name(PurpleAccount *account)
{
    (void)account;
    return "openvk_purple_test";
}

gboolean
openvk_account_get_download_avatars(PurpleAccount *account)
{
    (void)account;
    return FALSE;
}

void
openvk_connection_error(OpenVkConnection *conn, PurpleConnectionError reason,
                        const char *message)
{
	(void)conn;
	(void)reason;
	(void)message;
}

static void
test_chat_id_from_string(void)
{
    g_assert_cmpint(openvk_chat_id_from_string("123"), ==, 123);
    g_assert_cmpint(openvk_chat_id_from_string("#chat123"), ==, 123);
    g_assert_cmpint(openvk_chat_id_from_string(""), ==, 0);
    g_assert_cmpint(openvk_chat_id_from_string(NULL), ==, 0);
    g_assert_cmpint(openvk_chat_id_from_string("abc"), ==, 0);
    g_assert_cmpint(openvk_chat_id_from_string("-1"), ==, 0);
    g_assert_cmpint(openvk_chat_id_from_string("#chat"), ==, 0);
    g_assert_cmpint(openvk_chat_id_from_string("#chat0"), ==, 0);
}

static void
test_chat_peer_id(void)
{
    g_assert_cmpint(openvk_chat_peer_id(123), ==, 2000000123LL);
    g_assert_cmpint(openvk_chat_peer_id(0), ==, 0);
    g_assert_cmpint(openvk_chat_id_from_peer_id(2000000123LL), ==, 123);
    g_assert_cmpint(openvk_chat_id_from_peer_id(7), ==, 0);
}

static void
test_chat_member_id(void)
{
    cJSON *number = cJSON_CreateNumber(42);
    cJSON *object = cJSON_CreateObject();
    cJSON *null_item = NULL;

    cJSON_AddNumberToObject(object, "member_id", 7);
    g_assert_cmpint(openvk_chat_member_id(number), ==, 42);
    g_assert_cmpint(openvk_chat_member_id(object), ==, 7);
    g_assert_cmpint(openvk_chat_member_id(null_item), ==, 0);

    cJSON_Delete(number);
    cJSON_Delete(object);
}

static void
test_chat_is_admin(void)
{
    cJSON *settings = cJSON_CreateObject();
    cJSON *admin_ids = cJSON_CreateArray();

    cJSON_AddItemToObject(settings, "admin_ids", admin_ids);
    cJSON_AddItemToArray(admin_ids, cJSON_CreateNumber(7));
    g_assert(openvk_chat_is_admin(settings, 7));
    g_assert(!openvk_chat_is_admin(settings, 8));

    cJSON_Delete(settings);

    settings = cJSON_CreateObject();
    cJSON_AddNumberToObject(settings, "admin_id", 9);
    g_assert(openvk_chat_is_admin(settings, 9));
    g_assert(!openvk_chat_is_admin(settings, 7));
    cJSON_Delete(settings);

    settings = cJSON_CreateObject();
    cJSON_AddNumberToObject(settings, "owner_id", 10);
    g_assert(openvk_chat_is_admin(settings, 10));
    cJSON_Delete(settings);

    g_assert(!openvk_chat_is_admin(NULL, 7));
}

static void
test_seen_key(void)
{
    gchar *key = openvk_messages_seen_key(7, 42);

    g_assert_cmpstr(key, ==, "7:42");
    g_free(key);

    key = openvk_messages_seen_key(2000000123LL, 42);
    g_assert_cmpstr(key, ==, "2000000123:42");
    g_free(key);
}

static void
test_longpoll_event_chat_id(void)
{
    cJSON *event;
    gint64 chat_id = 0;

    /* Personal message event is not a chat event. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(100));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(0));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(7));
    g_assert(!openvk_longpoll_event_chat_id(event, &chat_id));
    g_assert_cmpint(chat_id, ==, 0);
    cJSON_Delete(event);

    /* Chat message event. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(100));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(0));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2000000123LL));
    g_assert(openvk_longpoll_event_chat_id(event, &chat_id));
    g_assert_cmpint(chat_id, ==, 123);
    cJSON_Delete(event);

    /* Event 51 with raw chat id. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(51));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(123));
    g_assert(openvk_longpoll_event_chat_id(event, &chat_id));
    g_assert_cmpint(chat_id, ==, 123);
    cJSON_Delete(event);

    /* Event 51 with full peer id. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(51));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2000000123LL));
    g_assert(openvk_longpoll_event_chat_id(event, &chat_id));
    g_assert_cmpint(chat_id, ==, 123);
    cJSON_Delete(event);

    /* Event 52. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(52));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2000000123LL));
    g_assert(openvk_longpoll_event_chat_id(event, &chat_id));
    g_assert_cmpint(chat_id, ==, 123);
    cJSON_Delete(event);

    /* Invalid events. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(100));
    g_assert(!openvk_longpoll_event_chat_id(event, &chat_id));
    cJSON_Delete(event);

    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateString("4"));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(100));
    g_assert(!openvk_longpoll_event_chat_id(event, &chat_id));
    cJSON_Delete(event);

    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(99));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(123));
    g_assert(!openvk_longpoll_event_chat_id(event, &chat_id));
    cJSON_Delete(event);
}

static void
test_chat_member_ids(void)
{
    cJSON *response;
    cJSON *settings;
    cJSON *items;
    cJSON *members;
    GArray *ids;
    gboolean found = FALSE;

    /* Authoritative member objects from response.items. */
    response = cJSON_CreateObject();
    items = cJSON_CreateArray();
    cJSON_AddItemToObject(response, "items", items);
    cJSON_AddItemToArray(items, cJSON_CreateNumber(42));
    cJSON_AddItemToArray(items, cJSON_CreateNumber(7));
    cJSON_AddItemToArray(items, cJSON_CreateNumber(42));
    ids = openvk_chat_member_ids(response, NULL, &found);
    g_assert(found);
    g_assert_cmpuint(ids->len, ==, 2);
    g_assert_cmpint(g_array_index(ids, gint64, 0), ==, 42);
    g_assert_cmpint(g_array_index(ids, gint64, 1), ==, 7);
    g_array_free(ids, TRUE);
    cJSON_Delete(response);

    /* settings.members is a fallback when items is absent. */
    settings = cJSON_CreateObject();
    members = cJSON_CreateArray();
    cJSON_AddItemToObject(settings, "members", members);
    cJSON_AddItemToArray(members, cJSON_CreateNumber(42));
    cJSON_AddItemToArray(members, cJSON_CreateNumber(7));
    cJSON_AddItemToArray(members, cJSON_CreateNumber(42));
    ids = openvk_chat_member_ids(NULL, settings, &found);
    g_assert(found);
    g_assert_cmpuint(ids->len, ==, 2);
    g_assert_cmpint(g_array_index(ids, gint64, 0), ==, 42);
    g_assert_cmpint(g_array_index(ids, gint64, 1), ==, 7);
    g_array_free(ids, TRUE);
    cJSON_Delete(settings);

    /* Empty items still falls back to a non-empty settings list. */
    response = cJSON_CreateObject();
    cJSON_AddItemToObject(response, "items", cJSON_CreateArray());
    settings = cJSON_CreateObject();
    members = cJSON_CreateArray();
    cJSON_AddItemToObject(settings, "members", members);
    cJSON_AddItemToArray(members, cJSON_CreateNumber(7));
    ids = openvk_chat_member_ids(response, settings, &found);
    g_assert(found);
    g_assert_cmpuint(ids->len, ==, 1);
    g_assert_cmpint(g_array_index(ids, gint64, 0), ==, 7);
    g_array_free(ids, TRUE);
    cJSON_Delete(settings);
    cJSON_Delete(response);

    /* An empty items array means "known to be empty", not "missing". */
    response = cJSON_CreateObject();
    cJSON_AddItemToObject(response, "items", cJSON_CreateArray());
    ids = openvk_chat_member_ids(response, NULL, &found);
    g_assert(found);
    g_assert_cmpuint(ids->len, ==, 0);
    g_array_free(ids, TRUE);
    cJSON_Delete(response);

    /* Without any member data the existing list must be kept. */
    ids = openvk_chat_member_ids(NULL, NULL, &found);
    g_assert(!found);
    g_assert_cmpuint(ids->len, ==, 0);
    g_array_free(ids, TRUE);
}

static void
test_chat_member_admin(void)
{
    cJSON *response;
    cJSON *items;
    cJSON *item;
    cJSON *settings;

    response = cJSON_CreateObject();
    items = cJSON_CreateArray();
    cJSON_AddItemToObject(response, "items", items);

    item = cJSON_CreateObject();
    cJSON_AddNumberToObject(item, "member_id", 7);
    cJSON_AddNumberToObject(item, "is_admin", 1);
    cJSON_AddItemToArray(items, item);

    item = cJSON_CreateObject();
    cJSON_AddNumberToObject(item, "member_id", 8);
    cJSON_AddNumberToObject(item, "is_admin", 0);
    cJSON_AddItemToArray(items, item);

    item = cJSON_CreateObject();
    cJSON_AddNumberToObject(item, "member_id", 9);
    cJSON_AddNumberToObject(item, "is_owner", 1);
    cJSON_AddItemToArray(items, item);

    g_assert(openvk_chat_member_is_admin(response, NULL, 7));
    g_assert(!openvk_chat_member_is_admin(response, NULL, 8));
    g_assert(openvk_chat_member_is_admin(response, NULL, 9));
    g_assert(!openvk_chat_member_is_admin(response, NULL, 42));
    g_assert(!openvk_chat_member_is_admin(response, NULL, 0));

    /* Fall back to chat_settings when items carry no flags. */
    settings = cJSON_CreateObject();
    cJSON_AddItemToObject(settings, "admin_ids", cJSON_CreateArray());
    cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(settings, "admin_ids"),
                         cJSON_CreateNumber(42));
    g_assert(openvk_chat_member_is_admin(NULL, settings, 42));
    g_assert(!openvk_chat_member_is_admin(NULL, settings, 7));

    cJSON_Delete(settings);
    cJSON_Delete(response);
}

static void
test_longpoll_parse_message(void)
{
    cJSON *event;
    cJSON *attachments;
    OpenVkLongpollMessage message;

    /* Full version-3 layout: text at 6, attachments at 7. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(3001));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(0));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2000000123LL));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1700000011));
    cJSON_AddItemToArray(event, cJSON_CreateString(""));
    cJSON_AddItemToArray(event, cJSON_CreateString("Hello from chat"));
    attachments = cJSON_CreateObject();
    cJSON_AddNumberToObject(attachments, "from", 7);
    cJSON_AddNumberToObject(attachments, "conversation_message_id", 3001);
    cJSON_AddItemToArray(event, attachments);

    g_assert(openvk_longpoll_parse_message(event, &message));
    g_assert_cmpint(message.message_id, ==, 3001);
    g_assert_cmpint(message.flags, ==, 0);
    g_assert_cmpint(message.peer_id, ==, 2000000123LL);
    g_assert_cmpint(message.timestamp, ==, 1700000011);
    g_assert_cmpstr(message.text, ==, "Hello from chat");
    g_assert(message.attachments != NULL);
    g_assert_cmpint(message.from_id, ==, 7);
    g_assert(!message.out);
    cJSON_Delete(event);

    /* Outgoing flag (bit 1) and sender from attachments. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(3000));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2000000123LL));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1700000010));
    cJSON_AddItemToArray(event, cJSON_CreateString(""));
    cJSON_AddItemToArray(event, cJSON_CreateString("Hi chat"));
    attachments = cJSON_CreateObject();
    cJSON_AddNumberToObject(attachments, "from", 42);
    cJSON_AddItemToArray(event, attachments);

    g_assert(openvk_longpoll_parse_message(event, &message));
    g_assert(message.out);
    g_assert_cmpint(message.from_id, ==, 42);
    cJSON_Delete(event);

    /* Older layout without the placeholder: text at index 5. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1001));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(0));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(7));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1700000000));
    cJSON_AddItemToArray(event, cJSON_CreateString("fallback text"));

    g_assert(openvk_longpoll_parse_message(event, &message));
    g_assert_cmpstr(message.text, ==, "fallback text");
    g_assert_cmpint(message.from_id, ==, 7);
    g_assert(!message.out);
    cJSON_Delete(event);

    /* A non-string at index 6 also falls back to index 5. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1001));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(0));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(7));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1700000000));
    cJSON_AddItemToArray(event, cJSON_CreateString("fallback 2"));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(0));

    g_assert(openvk_longpoll_parse_message(event, &message));
    g_assert_cmpstr(message.text, ==, "fallback 2");
    cJSON_Delete(event);

    /* Malformed events are rejected. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(8));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(7));
    g_assert(!openvk_longpoll_parse_message(event, &message));
    cJSON_Delete(event);

    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1));
    g_assert(!openvk_longpoll_parse_message(event, &message));
    cJSON_Delete(event);

    event = cJSON_CreateObject();
    g_assert(!openvk_longpoll_parse_message(event, &message));
    cJSON_Delete(event);

    g_assert(!openvk_longpoll_parse_message(NULL, &message));
    g_assert(!openvk_longpoll_parse_message(NULL, NULL));
}

static void
test_chat_membership(void)
{
    cJSON *settings;
    cJSON *response;
    cJSON *can_write;
    cJSON *members;

    /* Unknown state keeps the previous membership assumption. */
    settings = cJSON_CreateObject();
    g_assert(openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    /* OpenVK's explicit states. */
    settings = cJSON_CreateObject();
    cJSON_AddStringToObject(settings, "state", "in");
    g_assert(openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    settings = cJSON_CreateObject();
    cJSON_AddStringToObject(settings, "state", "left");
    g_assert(!openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    settings = cJSON_CreateObject();
    cJSON_AddStringToObject(settings, "state", "kicked");
    g_assert(!openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    /* The boolean flags carry the same information. */
    settings = cJSON_CreateObject();
    cJSON_AddBoolToObject(settings, "left", TRUE);
    g_assert(!openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    settings = cJSON_CreateObject();
    cJSON_AddBoolToObject(settings, "kicked", TRUE);
    g_assert(!openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    /* A read-only can_write reason for left/kicked also means "not a member". */
    settings = cJSON_CreateObject();
    can_write = cJSON_CreateObject();
    cJSON_AddItemToObject(settings, "can_write", can_write);
    cJSON_AddBoolToObject(can_write, "allowed", FALSE);
    cJSON_AddNumberToObject(can_write, "reason", 916);
    g_assert(!openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    settings = cJSON_CreateObject();
    can_write = cJSON_CreateObject();
    cJSON_AddItemToObject(settings, "can_write", can_write);
    cJSON_AddBoolToObject(can_write, "allowed", FALSE);
    cJSON_AddNumberToObject(can_write, "reason", 18);
    g_assert(openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    /* A non-empty members list is authoritative when the state is absent. */
    settings = cJSON_CreateObject();
    members = cJSON_CreateArray();
    cJSON_AddItemToObject(settings, "members", members);
    cJSON_AddItemToArray(members, cJSON_CreateNumber(7));
    cJSON_AddItemToArray(members, cJSON_CreateNumber(8));
    g_assert(openvk_chat_is_member(NULL, settings, 7));
    g_assert(!openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    /* An empty list does not prove anything on its own. */
    settings = cJSON_CreateObject();
    cJSON_AddItemToObject(settings, "members", cJSON_CreateArray());
    g_assert(openvk_chat_is_member(NULL, settings, 42));
    cJSON_Delete(settings);

    /* chat_settings can also be found inside the response. */
    response = cJSON_CreateObject();
    settings = cJSON_CreateObject();
    cJSON_AddItemToObject(response, "chat_settings", settings);
    cJSON_AddStringToObject(settings, "state", "left");
    g_assert(!openvk_chat_is_member(response, NULL, 42));
    cJSON_Delete(response);
}

static void
test_longpoll_parse_chat_action(void)
{
    OpenVkLongpollMessage message;
    OpenVkLongpollChatAction action;
    cJSON *event;
    cJSON *attachments;

    /* A self-kick service message of a group chat. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(3150));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2000000123LL));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1700000099));
    cJSON_AddItemToArray(event, cJSON_CreateString(""));
    cJSON_AddItemToArray(event, cJSON_CreateString("kicked user 42"));
    attachments = cJSON_CreateObject();
    cJSON_AddNumberToObject(attachments, "from", 7);
    cJSON_AddStringToObject(attachments, "source_act", "chat_kick_user");
    cJSON_AddStringToObject(attachments, "source_mid", "42");
    cJSON_AddItemToArray(event, attachments);

    g_assert(openvk_longpoll_parse_message(event, &message));
    g_assert(openvk_longpoll_parse_chat_action(&message, &action));
    g_assert_cmpstr(action.source_act, ==, "chat_kick_user");
    /* source_mid is a string in real responses. */
    g_assert_cmpint(action.mid, ==, 42);
    g_assert_cmpint(action.from, ==, 7);
    cJSON_Delete(event);

    /* Numeric source_mid must be accepted too. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(3151));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2000000123LL));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1700000100));
    cJSON_AddItemToArray(event, cJSON_CreateString(""));
    cJSON_AddItemToArray(event, cJSON_CreateString("invited user 8"));
    attachments = cJSON_CreateObject();
    cJSON_AddNumberToObject(attachments, "from", 7);
    cJSON_AddStringToObject(attachments, "source_act", "chat_invite_user");
    cJSON_AddNumberToObject(attachments, "source_mid", 8);
    cJSON_AddItemToArray(event, attachments);

    g_assert(openvk_longpoll_parse_message(event, &message));
    g_assert(openvk_longpoll_parse_chat_action(&message, &action));
    g_assert_cmpstr(action.source_act, ==, "chat_invite_user");
    g_assert_cmpint(action.mid, ==, 8);
    cJSON_Delete(event);

    /* A plain message has no action. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(3152));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(0));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(2000000123LL));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1700000101));
    cJSON_AddItemToArray(event, cJSON_CreateString(""));
    cJSON_AddItemToArray(event, cJSON_CreateString("hello"));
    attachments = cJSON_CreateObject();
    cJSON_AddNumberToObject(attachments, "from", 7);
    cJSON_AddItemToArray(event, attachments);

    g_assert(openvk_longpoll_parse_message(event, &message));
    g_assert(!openvk_longpoll_parse_chat_action(&message, &action));
    cJSON_Delete(event);

    /* Personal messages never carry a chat action. */
    event = cJSON_CreateArray();
    cJSON_AddItemToArray(event, cJSON_CreateNumber(4));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(3153));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(0));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(7));
    cJSON_AddItemToArray(event, cJSON_CreateNumber(1700000102));
    cJSON_AddItemToArray(event, cJSON_CreateString(""));
    cJSON_AddItemToArray(event, cJSON_CreateString("dm"));
    attachments = cJSON_CreateObject();
    cJSON_AddStringToObject(attachments, "source_act", "chat_kick_user");
    cJSON_AddItemToArray(event, attachments);

    g_assert(openvk_longpoll_parse_message(event, &message));
    g_assert(!openvk_longpoll_parse_chat_action(&message, &action));
    cJSON_Delete(event);

    g_assert(!openvk_longpoll_parse_chat_action(NULL, &action));
    g_assert(!openvk_longpoll_parse_chat_action(NULL, NULL));
}

static void
test_longpoll_action_classes(void)
{
    g_assert(openvk_longpoll_action_changes_members("chat_invite_user"));
    g_assert(openvk_longpoll_action_changes_members("chat_invite_user_by_link"));
    g_assert(openvk_longpoll_action_changes_members("chat_kick_user"));
    g_assert(openvk_longpoll_action_changes_members("chat_moderator_add"));
    g_assert(openvk_longpoll_action_changes_members("chat_moderator_remove"));
    g_assert(!openvk_longpoll_action_changes_members("chat_title_update"));
    g_assert(!openvk_longpoll_action_changes_members(""));
    g_assert(!openvk_longpoll_action_changes_members(NULL));

    g_assert(openvk_longpoll_action_changes_metadata("chat_create"));
    g_assert(openvk_longpoll_action_changes_metadata("chat_title_update"));
    g_assert(openvk_longpoll_action_changes_metadata("chat_photo_update"));
    g_assert(openvk_longpoll_action_changes_metadata("chat_photo_remove"));
    g_assert(openvk_longpoll_action_changes_metadata("chat_pin_message"));
    g_assert(openvk_longpoll_action_changes_metadata("chat_unpin_message"));
    g_assert(!openvk_longpoll_action_changes_metadata("chat_invite_user"));
    g_assert(!openvk_longpoll_action_changes_metadata(NULL));
}

static void
test_chat_access_denied_code(void)
{
    g_assert(!openvk_chat_access_denied_code(0, NULL));
    g_assert(!openvk_chat_access_denied_code(5, NULL));
    g_assert(!openvk_chat_access_denied_code(100, NULL));
    g_assert(openvk_chat_access_denied_code(917, NULL));
    g_assert(openvk_chat_access_denied_code(15, "Access denied"));
    /* The IM-disabled notification is reported with code 15 as well and must
     * not be confused with a chat access denial. */
    g_assert(!openvk_chat_access_denied_code(
        15, "IM Service is disabled on this instance"));
}

static void
test_chat_window_closed_regression(void)
{
    OpenVkConnection conn;

    memset(&conn, 0, sizeof(conn));
    conn.closing = FALSE;
    openvk_conversations_init(&conn);
    openvk_messages_init(&conn);
    g_hash_table_replace(conn.chats, g_strdup("123"), g_strdup("Test chat"));

    /*
     * Regression for M4: closing a chat window is a local operation.
     * Nothing may reach the server: no pending leave request, no HTTP
     * request, and the cached chat entry survives for the next open.
     */
    openvk_chat_window_closed(&conn, 123);
    g_assert(conn.requests == NULL);
    g_assert(conn.chat_leave_requests == NULL);
    g_assert(conn.chat_refresh_requests == NULL);
    g_assert_cmpstr(g_hash_table_lookup(conn.chats, "123"), ==, "Test chat");

    /* The helper must tolerate incomplete connections. */
    conn.closing = TRUE;
    openvk_chat_window_closed(&conn, 123);
    conn.closing = FALSE;
    openvk_chat_window_closed(&conn, 0);
    openvk_chat_window_closed(NULL, 123);

    g_assert_cmpstr(g_hash_table_lookup(conn.chats, "123"), ==, "Test chat");

    openvk_conversations_free(&conn);
    openvk_messages_free(&conn);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/chat/id-from-string", test_chat_id_from_string);
    g_test_add_func("/chat/peer-id", test_chat_peer_id);
    g_test_add_func("/chat/member-id", test_chat_member_id);
    g_test_add_func("/chat/is-admin", test_chat_is_admin);
    g_test_add_func("/chat/member-ids", test_chat_member_ids);
    g_test_add_func("/chat/member-admin", test_chat_member_admin);
    g_test_add_func("/chat/membership", test_chat_membership);
    g_test_add_func("/chat/access-denied-code", test_chat_access_denied_code);
    g_test_add_func("/chat/window-closed-regression",
                    test_chat_window_closed_regression);
    g_test_add_func("/messages/seen-key", test_seen_key);
    g_test_add_func("/longpoll/event-chat-id", test_longpoll_event_chat_id);
    g_test_add_func("/longpoll/parse-message", test_longpoll_parse_message);
    g_test_add_func("/longpoll/parse-chat-action",
                    test_longpoll_parse_chat_action);
    g_test_add_func("/longpoll/action-classes", test_longpoll_action_classes);

    return g_test_run();
}

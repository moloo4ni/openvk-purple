#ifndef OPENVK_H
#define OPENVK_H

#include <glib.h>

#include <libpurple/account.h>
#include <libpurple/connection.h>

#define OPENVK_PLUGIN_ID "prpl-openvk"
#define OPENVK_VERSION "0.1.0"
#define OPENVK_DEBUG_CATEGORY "openvk"
#define OPENVK_DEFAULT_API_BASE "https://api.openvk.org"
#define OPENVK_DEFAULT_AUTH_MODE "password"
#define OPENVK_DEFAULT_API_VERSION "5.131"
#define OPENVK_DEFAULT_CLIENT_NAME "openvk_purple"

typedef struct _OpenVkConnection OpenVkConnection;
typedef struct _OpenVkHttpRequest OpenVkHttpRequest;
typedef struct _OpenVkPeer OpenVkPeer;
typedef struct _OpenVkLongpoll OpenVkLongpoll;
typedef struct _OpenVkConversationsLoad OpenVkConversationsLoad;

typedef enum {
	OPENVK_AUTH_STATE_NONE = 0,
	OPENVK_AUTH_STATE_TOKEN,
	OPENVK_AUTH_STATE_2FA,
	OPENVK_AUTH_STATE_PROFILE,
	OPENVK_AUTH_STATE_CONNECTED
} OpenVkAuthState;

struct _OpenVkConnection {
	PurpleConnection *gc;
	PurpleAccount *account;
	gboolean closing;
	gchar *api_base;
	gchar *api_version;
	gchar *token;
	gint64 user_id;
	OpenVkAuthState auth_state;
	guint twofa_attempts;
	GList *requests;
	GHashTable *peers;
	GHashTable *chats;
	GQueue *avatar_queue;
	guint avatar_active;
	gboolean conversations_loading;
	OpenVkConversationsLoad *conversations;
	OpenVkLongpoll *longpoll;

	GHashTable *seen_messages;
	/*
	 * random_id of every messages.send this plugin issued and has a
	 * stake in, keyed by the decimal random_id; the value records the
	 * peer and, for outcomes that stayed ambiguous, a deadline (see
	 * OpenVkOwnRandomRecord in messages.h).  Used to tell the own
	 * long-poll echoes from messages the account sent through another
	 * client; active sends never expire, ambiguous tombstones do.
	 */
	GHashTable *own_random_ids;
	GHashTable *last_message_by_peer;
	GHashTable *read_throttle;
	GQueue *send_queue;
	GList *message_fetches;
	GList *history_requests;
	GList *pending_sends;
	GList *chat_topic_requests;
	GList *chat_refresh_requests;
	GList *chat_leave_requests;
	GHashTable *chat_refresh_generations;
};

OpenVkConnection *openvk_connection_new(PurpleConnection *gc);
void openvk_connection_free(OpenVkConnection *conn);
void openvk_connection_error(OpenVkConnection *conn,
                             PurpleConnectionError reason,
                             const char *message);

const char *openvk_account_get_api_base(PurpleAccount *account);
const char *openvk_account_get_auth_mode(PurpleAccount *account);
const char *openvk_account_get_api_version(PurpleAccount *account);
const char *openvk_account_get_client_name(PurpleAccount *account);
gboolean openvk_account_get_download_avatars(PurpleAccount *account);

void openvk_login(PurpleAccount *account);
void openvk_close(PurpleConnection *gc);

#endif /* OPENVK_H */

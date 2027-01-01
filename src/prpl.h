#ifndef OPENVK_PRPL_H
#include "openvk.h"
#define OPENVK_PRPL_H

#include <libpurple/prpl.h>

extern PurplePluginProtocolInfo openvk_prpl_info;

void openvk_prpl_init(void);

void openvk_chat_topic_requests_free(OpenVkConnection *conn);

#endif /* OPENVK_PRPL_H */

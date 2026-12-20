/* SPDX-License-Identifier: MIT */
#pragma once

#include <avahi-client/lookup.h>
#include <pipewire/pipewire.h>

/* A resolved service is borrowed until the next change notification. */
struct mdns_record {
	char *name;
	char address[AVAHI_ADDRESS_STR_MAX];
	uint16_t port;
	struct pw_properties *txt;
};

struct mdns_events {
	/* Return true for redundant paths to the same logical endpoint. */
	bool (*same)(const struct mdns_record *a, const struct mdns_record *b);
	void (*changed)(void *data, const struct mdns_record *old,
			const struct mdns_record *current);
	void (*running)(void *data, bool running);
};

struct mdns {
	struct pw_loop *loop;
	AvahiPoll *poll;
	AvahiClient *client;
	AvahiServiceBrowser *browser;
	struct spa_list paths;
	struct spa_source *retry;
	const struct mdns_events *events;
	void *data;
	const char *type;
	AvahiProtocol protocol;
	bool local;
};

int mdns_start(struct mdns *m, struct pw_loop *loop, const char *type,
	       AvahiProtocol protocol, bool local,
	       const struct mdns_events *events, void *data);
void mdns_stop(struct mdns *m);

void retry_arm(struct pw_loop *loop, struct spa_source **timer,
	       spa_source_timer_func_t callback, void *data);
void retry_cancel(struct pw_loop *loop, struct spa_source **timer);

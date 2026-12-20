/* SPDX-License-Identifier: MIT
 *
 * pipewire-rtp-zeroconf — mDNS/RTP discover module.
 *
 * Browses Avahi for _pipewire-rtp._udp services and, for each peer
 * card, instantiates a local virtual Audio/Sink (libpipewire-module-rtp-sink)
 * or Audio/Source (libpipewire-module-rtp-source) with deterministic
 * names so per-app routing survives reconnect.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <spa/utils/result.h>
#include <spa/utils/string.h>

#define PTIME_BUF_LEN 32

#include <pipewire/pipewire.h>
#include <pipewire/impl.h>

#include <avahi-client/client.h>
#include <avahi-client/lookup.h>
#include <avahi-client/publish.h>
#include <avahi-common/error.h>
#include <avahi-common/malloc.h>
#include <avahi-common/alternative.h>
#include <avahi-common/domain.h>

#include <pipewire/extensions/metadata.h>

#include "mdns.h"
#include "common.h"
#include "peer-device.h"

/* Metadata key prefix for runtime per-peer-card toggles.
 *   pipewire-rtp-zeroconf.discover.<peer-host>.<peer-node>.enabled = "true"|"false"
 * Subject = 0. Default (key absent) = enabled.
 */
#define PWNZ_META_PREFIX        "pipewire-rtp-zeroconf.discover."
#define PWNZ_META_SUFFIX_EN     ".enabled"
#define PWNZ_META_SUFFIX_PROF   ".profile"
/* (Variant 4 used PWNZ_META_SUFFIX; that constant stayed for the
 * boolean enable key. Profile string key added in Stage 24 follow-up.) */
#define PWNZ_META_SUFFIX        PWNZ_META_SUFFIX_EN

#define NAME "mdns-rtp-discover"

PW_LOG_TOPIC_STATIC(mod_topic, "mod." NAME);
#define PW_LOG_TOPIC_DEFAULT mod_topic

#define MODULE_USAGE \
	"( discover.sink=<bool, default true> ) " \
	"( discover.source=<bool, default false> ) " \
	"( discover.source-on-demand=<bool, default true> ) " \
	"( discover.local=<bool, default false> ) " \
	"( discover.protocol=<ipv4|ipv6|any, default ipv4> ) "

static const struct spa_dict_item module_props[] = {
	{ PW_KEY_MODULE_AUTHOR, "pipewire-rtp-zeroconf" },
	{ PW_KEY_MODULE_DESCRIPTION, "Discover remote PipeWire audio over mDNS+RTP" },
	{ PW_KEY_MODULE_USAGE, MODULE_USAGE },
	{ PW_KEY_MODULE_VERSION, PACKAGE_VERSION },
};

struct impl;
struct peer_card;

/* One Avahi service = one direction (sink OR source) of a peer card. */
struct tunnel {
	struct spa_list link;            /* into peer_card::tunnels */
	struct spa_list impl_link;       /* into impl::tunnels (flat lookup) */
	struct peer_card *card;

	const struct mdns_record *record;
	bool is_sink_mode;

	struct pw_impl_module *rtp_mod;
	struct spa_hook rtp_mod_listener;

	struct spa_source *reload_timer;

	/* On-demand input: track the local virtual mic node created by
	 * libpipewire-module-rtp-source so we only publish the back-channel
	 * Avahi request while an application is actually consuming audio
	 * from it. Meaningful for source-mode tunnels only. */
	char  *local_node_name;          /* expected PW_KEY_NODE_NAME */
	struct pw_impl_node *local_node; /* bound after registry sees it */
	struct spa_hook local_node_listener;
	uint32_t local_node_id;          /* registry global id, 0 = unbound */
	bool   local_node_running;       /* PW_NODE_STATE_RUNNING */
};

/* Aggregates all directions of one peer card into a single PipeWire
 * Audio/Device with a direction-aware profile dropdown
 * (Off / Output / Output+Input / Input as available). */
struct peer_card {
	struct spa_list link;
	struct impl *impl;

	char *peer_host;     /* TXT host */
	char *card_name;     /* TXT card-name (grouping key) */
	char *description;   /* user-facing label */

	uint32_t available_dirs;   /* OR of PEER_DIR_* the card actually offers */
	struct spa_list tunnels;   /* of struct tunnel via tunnel::link */
	struct peer_device *device;

	/* When the user picks an Input profile for this card AND the peer
	 * publishes its source-direction as unicast, we publish a
	 * back-channel request via Avahi so the speaker knows to start
	 * sending. The request stays up until the profile leaves Input. */
	AvahiEntryGroup *req_entry_group;
	uint16_t req_port;            /* local UDP port advertised in request */
	char req_service_name[128];
	struct spa_source *req_retry;

	/* Debounce timer for on-demand withdraw: when local virtual mic
	 * goes idle we wait ~1.5s before pulling the Avahi request so a
	 * quick stop/start (pavucontrol level test, app reconnect) doesn't
	 * churn the publish side's ALSA mic open/close. NULL when unarmed. */
	struct spa_source *req_withdraw_timer;
};

struct meta_entry {
	struct spa_list link;
	char *key_tail;   /* peer-host.peer-card */
	bool  enabled_set;
	bool  enabled;
	bool  profile_set;
	char *profile_str;
};

struct impl {
	struct pw_context *context;
	struct pw_impl_module *module;
	struct spa_hook module_listener;

	struct pw_properties *props;

	/* PW client + registry + default metadata (bound lazily). */
	struct pw_core *core;
	struct spa_hook core_proxy_listener;
	struct spa_hook core_listener;
	struct pw_registry *registry;
	struct spa_hook registry_listener;
	struct pw_proxy *metadata;
	struct spa_hook metadata_listener;
	uint32_t metadata_id;
	struct spa_list meta_entries;

	struct mdns mdns;

	struct pw_loop *loop;            /* main loop (for debounce timers) */

	bool discover_sink;
	bool discover_source;
	bool discover_local;
	bool source_on_demand;           /* default true: publish back-channel
					  * request only while a local app is
					  * actively recording from the virtual
					  * mic. false = legacy always-on while
					  * profile=Input. */
	AvahiProtocol discover_protocol;  /* AVAHI_PROTO_INET | INET6 | UNSPEC */

	double   ptime_ms;
	uint32_t latency_ms;

	char host_name[256];

	struct spa_list tunnels;  /* flat list, impl_link */
	struct spa_list cards;    /* of struct peer_card */
};

static void tunnel_free(struct tunnel *t);
static void tunnel_clear_local_node(struct tunnel *t);
static void peer_card_free(struct peer_card *c);
static int load_local_endpoint(struct tunnel *t);
static void tunnel_arm_reload(struct tunnel *t);
static bool tunnel_wanted(struct tunnel *t);

static struct peer_card *find_card(struct impl *impl,
				   const char *peer_host, const char *card_name)
{
	struct peer_card *c;
	spa_list_for_each(c, &impl->cards, link) {
		if (spa_streq(c->peer_host, peer_host) &&
		    spa_streq(c->card_name, card_name))
			return c;
	}
	return NULL;
}

/* -- helper: derive metadata-key-tail and lookup --------------------- */

static char *make_key_tail(const char *peer_host, const char *peer_node)
{
	char *out = NULL;
	if (asprintf(&out, "%s.%s", peer_host, peer_node) < 0)
		return NULL;
	return out;
}

static struct meta_entry *meta_find(struct impl *impl, const char *key_tail)
{
	struct meta_entry *e;
	spa_list_for_each(e, &impl->meta_entries, link)
		if (spa_streq(e->key_tail, key_tail))
			return e;
	return NULL;
}

static bool is_enabled(struct impl *impl, const char *peer_host, const char *card_name)
{
	char *kt = make_key_tail(peer_host, card_name);
	if (kt == NULL)
		return true;
	struct meta_entry *e = meta_find(impl, kt);
	free(kt);
	return e == NULL || !e->enabled_set ? true : e->enabled;
}

/* Returns -1 if no stored profile; otherwise a bitmask of PEER_DIR_*. */
static int stored_profile(struct impl *impl, const char *peer_host,
			  const char *card_name)
{
	char *kt = make_key_tail(peer_host, card_name);
	if (kt == NULL)
		return -1;
	struct meta_entry *e = meta_find(impl, kt);
	free(kt);
	if (e == NULL || !e->profile_set || e->profile_str == NULL)
		return -1;
	if (spa_streq(e->profile_str, "off"))          return 0;
	if (spa_streq(e->profile_str, "output"))       return PEER_DIR_OUTPUT;
	if (spa_streq(e->profile_str, "input"))        return PEER_DIR_INPUT;
	if (spa_streq(e->profile_str, "output+input")) return PEER_DIR_OUTPUT | PEER_DIR_INPUT;
	return -1;
}

static void meta_entry_free(struct meta_entry *e)
{
	spa_list_remove(&e->link);
	free(e->key_tail);
	free(e->profile_str);
	free(e);
}

static const char *dirs_to_profile_name(uint32_t dirs)
{
	switch (dirs) {
	case 0:                                   return "off";
	case PEER_DIR_OUTPUT:                     return "output";
	case PEER_DIR_INPUT:                      return "input";
	case PEER_DIR_OUTPUT | PEER_DIR_INPUT:    return "output+input";
	default: return NULL;
	}
}

/* Write our chosen profile to PW metadata so it survives module reload
 * (or peer-down/up). No-op if metadata not bound (= no WP running). */
static void persist_profile(struct impl *impl,
			    const char *peer_host, const char *card_name,
			    uint32_t active_dirs)
{
	if (impl->metadata == NULL)
		return;
	const char *name = dirs_to_profile_name(active_dirs);
	if (name == NULL)
		return;
	char key[256];
	snprintf(key, sizeof(key), "%s%s.%s%s",
		 PWNZ_META_PREFIX, peer_host, card_name, PWNZ_META_SUFFIX_PROF);
	pw_metadata_set_property((struct pw_metadata *) impl->metadata,
				 PW_ID_CORE, key, "Spa:String:JSON", name);
}

/* -- helpers ----------------------------------------------------------- */

static char *sanitize_for_node_name(const char *s)
{
	char *out = strdup(s);
	if (!out)
		return NULL;
	for (char *p = out; *p; p++) {
		if (!((*p >= 'a' && *p <= 'z') ||
		      (*p >= 'A' && *p <= 'Z') ||
		      (*p >= '0' && *p <= '9') ||
		      *p == '.' || *p == '_' || *p == '-'))
			*p = '_';
	}
	return out;
}

/* -- child module loading --------------------------------------------- */

static void unload_local_endpoint(struct tunnel *t)
{
	/* A deliberate unload supersedes any pending auto-reconnect. */
	retry_cancel(t->card->impl->loop, &t->reload_timer);
	/* Drop the local_node listener BEFORE destroying the rtp module —
	 * pw_impl_module_destroy tears down the stream's impl-node, which
	 * would fire local_node_destroyed at us anyway, but doing it here
	 * avoids any ordering surprise if WP holds references. */
	tunnel_clear_local_node(t);
	if (t->rtp_mod) {
		spa_hook_remove(&t->rtp_mod_listener);
		pw_impl_module_destroy(t->rtp_mod);
		t->rtp_mod = NULL;
	}
}

/* Bring the rtp child module into the requested state. */
static void tunnel_set_loaded(struct tunnel *t, bool loaded)
{
	if (!loaded) {
		unload_local_endpoint(t);
	} else if (!t->rtp_mod && !t->reload_timer) {
		if (load_local_endpoint(t) < 0)
			tunnel_arm_reload(t);
	}
}

/* -- on-demand input: track local virtual mic node ------------------ */

static void card_update_request(struct peer_card *c);

static void local_node_destroyed(void *data)
{
	struct tunnel *t = data;
	if (t->local_node == NULL)
		return;       /* already cleared via tunnel_clear_local_node */
	spa_hook_remove(&t->local_node_listener);
	t->local_node = NULL;
	t->local_node_id = 0;
	t->local_node_running = false;
	if (t->card)
		card_update_request(t->card);
}

static void local_node_state_changed(void *data,
				     enum pw_node_state old SPA_UNUSED,
				     enum pw_node_state state,
				     const char *error SPA_UNUSED)
{
	struct tunnel *t = data;
	bool running = (state == PW_NODE_STATE_RUNNING);
	if (running == t->local_node_running)
		return;
	t->local_node_running = running;
	pw_log_info("on-demand: '%s' → %s", t->local_node_name,
		    pw_node_state_as_string(state));
	if (t->card)
		card_update_request(t->card);
}

static const struct pw_impl_node_events local_node_events = {
	PW_VERSION_IMPL_NODE_EVENTS,
	.destroy = local_node_destroyed,
	.state_changed = local_node_state_changed,
};

static void tunnel_clear_local_node(struct tunnel *t)
{
	if (t->local_node != NULL) {
		spa_hook_remove(&t->local_node_listener);
		t->local_node = NULL;
	}
	t->local_node_id = 0;
	t->local_node_running = false;
	free(t->local_node_name);
	t->local_node_name = NULL;
}

/* -- Avahi request-record (Stage 24b unicast back-channel) ---------- */

/* Reuse released ports across peer reboots. Keep the port reserved for
 * this card while the mic is idle or its profile is off. */
static uint16_t request_port(struct peer_card *c)
{
	if (c->req_port)
		return c->req_port;
	for (unsigned port = PWNZ_DEFAULT_PORT_BASE + PWNZ_DEFAULT_PORT_RANGE;
	     port <= UINT16_MAX; port++) {
		struct peer_card *other;
		bool used = false;
		spa_list_for_each(other, &c->impl->cards, link) {
			if (other->req_port == port) {
				used = true;
				break;
			}
		}
		if (!used)
			return c->req_port = port;
	}
	return 0;
}

static void card_withdraw_request(struct peer_card *c);

static void request_retry(void *data, uint64_t expirations SPA_UNUSED)
{
	struct peer_card *c = data;
	card_withdraw_request(c);
	card_update_request(c);
}

static void req_entry_group_cb(AvahiEntryGroup *g, AvahiEntryGroupState state,
			       void *userdata)
{
	struct peer_card *c = userdata;
	switch (state) {
	case AVAHI_ENTRY_GROUP_ESTABLISHED:
		pw_log_info("request '%s' established", c->req_service_name);
		break;
	case AVAHI_ENTRY_GROUP_COLLISION: {
		char *alt = avahi_alternative_service_name(c->req_service_name);
		if (alt) {
			snprintf(c->req_service_name, sizeof(c->req_service_name),
				 "%s", alt);
			avahi_free(alt);
		}
		retry_arm(c->impl->loop, &c->req_retry, request_retry, c);
		break;
	}
	case AVAHI_ENTRY_GROUP_FAILURE:
		pw_log_error("request entry group failure: %s",
			     avahi_strerror(avahi_client_errno(
					     avahi_entry_group_get_client(g))));
		retry_arm(c->impl->loop, &c->req_retry, request_retry, c);
		break;
	default:
		break;
	}
}

static int card_publish_request(struct peer_card *c)
{
	struct impl *impl = c->impl;

	if (impl->mdns.client == NULL ||
	    avahi_client_get_state(impl->mdns.client) != AVAHI_CLIENT_S_RUNNING)
		return 0;

	if (c->req_entry_group != NULL)
		return 0;  /* already up */

	if (!c->req_service_name[0]) {
		/* Long card names often share a prefix. Fit the full identity
		 * into a DNS label using a stable hash. */
		uint32_t h = fnv1a_32(c->peer_host, c->card_name);
		snprintf(c->req_service_name, sizeof(c->req_service_name),
			 "%.16s: req %.10s %08x", impl->host_name, c->peer_host, h);
	}

	c->req_entry_group = avahi_entry_group_new(impl->mdns.client,
						   req_entry_group_cb, c);
	if (c->req_entry_group == NULL) {
		pw_log_error("avahi_entry_group_new (req): %s",
			     avahi_strerror(avahi_client_errno(impl->mdns.client)));
		return -1;
	}

	AvahiStringList *t = NULL;
	char buf[32];
	t = avahi_string_list_add_pair(t, PWNZ_TXT_HOST, impl->host_name);
	t = avahi_string_list_add_pair(t, PWNZ_TXT_TARGET_HOST, c->peer_host);
	t = avahi_string_list_add_pair(t, PWNZ_TXT_TARGET_CARD, c->card_name);
	snprintf(buf, sizeof(buf), "%u", impl->latency_ms);
	t = avahi_string_list_add_pair(t, "latency-msec", buf);

	int err = avahi_entry_group_add_service_strlst(
		c->req_entry_group,
		AVAHI_IF_UNSPEC, AVAHI_PROTO_UNSPEC, 0,
		c->req_service_name,
		PWNZ_REQUEST_SERVICE_TYPE,
		NULL, NULL, c->req_port, t);
	avahi_string_list_free(t);
	if (err < 0) {
		pw_log_error("avahi_entry_group_add_service (req): %s",
			     avahi_strerror(err));
		avahi_entry_group_free(c->req_entry_group);
		c->req_entry_group = NULL;
		return -1;
	}
	if ((err = avahi_entry_group_commit(c->req_entry_group)) < 0) {
		pw_log_error("avahi_entry_group_commit (req): %s",
			     avahi_strerror(err));
		avahi_entry_group_free(c->req_entry_group);
		c->req_entry_group = NULL;
		return -1;
	}
	pw_log_info("published request '%s' port=%u (asking %s:%s)",
		    c->req_service_name, c->req_port, c->peer_host, c->card_name);
	return 0;
}

static void card_withdraw_request(struct peer_card *c)
{
	retry_cancel(c->impl->loop, &c->req_retry);
	if (c->req_entry_group) {
		avahi_entry_group_free(c->req_entry_group);
		c->req_entry_group = NULL;
		pw_log_info("withdrew request '%s'", c->req_service_name);
	}
}

/* Should this card maintain an outgoing request right now?
 *
 * Always required: Input direction is active AND at least one source-mode
 * tunnel uses unicast transport.
 *
 * When source_on_demand is enabled (default), additionally require that
 * at least one matching tunnel's local virtual mic node is in
 * PW_NODE_STATE_RUNNING — i.e. a local app is actually recording. This
 * stops the publish host from streaming mic audio over the network 24/7
 * while nothing on this host is consuming it. */
static bool card_needs_request(struct peer_card *c)
{
	uint32_t active = c->device ? peer_device_get_active_dirs(c->device) : 0;
	if (!(active & PEER_DIR_INPUT))
		return false;
	struct tunnel *t;
	spa_list_for_each(t, &c->tunnels, link) {
		if (t->is_sink_mode)
			continue;
		bool is_mc = spa_streq(pw_properties_get(t->record->txt, PWNZ_TXT_TRANSPORT), "multicast");
		if (is_mc)
			continue;
		if (!t->rtp_mod)
			continue;
		if (c->impl->source_on_demand) {
			if (!t->local_node_running)
				continue;       /* nobody recording */
		}
		return true;
	}
	return false;
}

static void req_withdraw_timer_cb(void *userdata, uint64_t expirations SPA_UNUSED)
{
	struct peer_card *c = userdata;
	struct impl *impl = c->impl;
	if (c->req_withdraw_timer) {
		pw_loop_destroy_source(impl->loop, c->req_withdraw_timer);
		c->req_withdraw_timer = NULL;
	}
	/* Re-evaluate: a record stream may have re-attached while we waited. */
	if (!card_needs_request(c))
		card_withdraw_request(c);
}

static void card_cancel_withdraw_timer(struct peer_card *c)
{
	if (c->req_withdraw_timer) {
		pw_loop_destroy_source(c->impl->loop, c->req_withdraw_timer);
		c->req_withdraw_timer = NULL;
	}
}

static void card_update_request(struct peer_card *c)
{
	bool needs = card_needs_request(c);
	if (needs) {
		card_cancel_withdraw_timer(c);
		if (!c->req_entry_group && !c->req_retry && card_publish_request(c) < 0)
			retry_arm(c->impl->loop, &c->req_retry, request_retry, c);
		return;
	}
	retry_cancel(c->impl->loop, &c->req_retry);
	if (c->req_entry_group == NULL)
		return;
	/* Legacy (always-on) path: withdraw immediately when profile flips
	 * off. On-demand path: debounce ~1.5s so a quick app stop/start does
	 * not churn the publish-side ALSA open/close. */
	if (!c->impl->source_on_demand) {
		card_withdraw_request(c);
		return;
	}
	if (c->req_withdraw_timer != NULL)
		return;       /* already armed */
	c->req_withdraw_timer = pw_loop_add_timer(c->impl->loop,
						  req_withdraw_timer_cb, c);
	if (c->req_withdraw_timer == NULL) {
		card_withdraw_request(c);
		return;
	}
	struct timespec v = { .tv_sec = 1, .tv_nsec = 500 * 1000 * 1000 };
	pw_loop_update_timer(c->impl->loop, c->req_withdraw_timer,
			     &v, NULL, false);
}

/* Called by peer_device when the user picks a new profile via
 * pavucontrol / pw-cli set-param. active_dirs is the bitmask of the
 * directions the user wants on: 0 = Off, OUTPUT = playback only,
 * OUTPUT|INPUT = duplex, etc. Load/unload each tunnel based on its
 * direction matching the mask. */
static int card_profile_cb(void *user_data, uint32_t active_dirs, bool user_change)
{
	struct peer_card *c = user_data;
	struct tunnel *t;
	pw_log_info("profile change for card '%s/%s' → 0x%x (output=%d input=%d)",
		    c->peer_host, c->card_name, active_dirs,
		    !!(active_dirs & PEER_DIR_OUTPUT),
		    !!(active_dirs & PEER_DIR_INPUT));
	spa_list_for_each(t, &c->tunnels, link) {
		uint32_t need = t->is_sink_mode ? PEER_DIR_OUTPUT : PEER_DIR_INPUT;
		tunnel_set_loaded(t, (active_dirs & need) != 0);
	}
	card_update_request(c);
	/* A disappearing direction can temporarily clamp a duplex profile.
	 * Only an explicit profile selection should replace the preference. */
	if (user_change)
		persist_profile(c->impl, c->peer_host, c->card_name, active_dirs);
	return 0;
}

static uint32_t card_default_dirs(struct peer_card *c)
{
	struct impl *impl = c->impl;
	uint32_t want = 0;
	if (impl->discover_sink   && (c->available_dirs & PEER_DIR_OUTPUT))
		want |= PEER_DIR_OUTPUT;
	if (impl->discover_source && (c->available_dirs & PEER_DIR_INPUT))
		want |= PEER_DIR_INPUT;
	return want;
}

static uint32_t card_desired_dirs(struct peer_card *c)
{
	if (!is_enabled(c->impl, c->peer_host, c->card_name))
		return 0;
	int saved = stored_profile(c->impl, c->peer_host, c->card_name);
	return saved >= 0 ? (uint32_t)saved & c->available_dirs : card_default_dirs(c);
}

static void card_apply_state(struct peer_card *c)
{
	uint32_t want = card_desired_dirs(c);
	if (c->device)
		peer_device_set_active_dirs(c->device, want);
	else
		card_profile_cb(c, want, false);
}

/* Does the active profile still want this tunnel's direction loaded? */
static bool tunnel_wanted(struct tunnel *t)
{
	uint32_t active = t->card->device ? peer_device_get_active_dirs(t->card->device)
					 : card_desired_dirs(t->card);
	uint32_t need = t->is_sink_mode ? PEER_DIR_OUTPUT : PEER_DIR_INPUT;
	return (active & need) != 0;
}

static void tunnel_reload_timer_cb(void *data, uint64_t expirations SPA_UNUSED)
{
	struct tunnel *t = data;
	retry_cancel(t->card->impl->loop, &t->reload_timer);
	/* Re-check: the user may have switched the profile off during the
	 * backoff window, or BROWSER_REMOVE may have torn the peer down. */
	if (t->rtp_mod == NULL && tunnel_wanted(t)) {
		pw_log_info("auto-reconnect: reloading rtp child for '%s'",
			    t->record->name);
		tunnel_set_loaded(t, true);
		if (t->card)
			card_update_request(t->card);
	}
}

static void tunnel_arm_reload(struct tunnel *t)
{
	retry_arm(t->card->impl->loop, &t->reload_timer, tunnel_reload_timer_cb, t);
}

static void rtp_mod_destroyed(void *data)
{
	struct tunnel *t = data;
	spa_hook_remove(&t->rtp_mod_listener);
	t->rtp_mod = NULL;
	tunnel_clear_local_node(t);
	card_update_request(t->card);
	/* We only reach here on an UNEXPECTED death — the deliberate unload
	 * path (unload_local_endpoint) removes this listener first. If the
	 * profile still wants this direction, schedule an auto-reconnect so
	 * the node doesn't silently disappear from pavucontrol. */
	if (tunnel_wanted(t)) {
		pw_log_info("rtp child for '%s' died unexpectedly — "
			    "auto-reconnect armed (2s)", t->record->name);
		tunnel_arm_reload(t);
	}
}

static const struct pw_impl_module_events rtp_mod_events = {
	PW_VERSION_IMPL_MODULE_EVENTS,
	.destroy = rtp_mod_destroyed,
};

static int load_local_endpoint(struct tunnel *t)
{
	const struct mdns_record *r = t->record;
	const struct pw_properties *txt = r->txt;
	const char *peer_node = pw_properties_get(txt, PWNZ_TXT_NODE_NAME);
	const char *rate = pw_properties_get(txt, PWNZ_TXT_RATE) ?: "48000";
	const char *channels = pw_properties_get(txt, PWNZ_TXT_CHANNELS) ?: "2";
	const char *format = pw_properties_get(txt, PWNZ_TXT_FORMAT) ?: PWNZ_DEFAULT_FORMAT;
	const char *codec = pw_properties_get(txt, PWNZ_TXT_CODEC) ?: PWNZ_DEFAULT_CODEC;
	const char *description = pw_properties_get(txt, PWNZ_TXT_DESCRIPTION) ?: peer_node;
	const char *transport = pw_properties_get(txt, PWNZ_TXT_TRANSPORT);
	const char *multicast_ip = pw_properties_get(txt, PWNZ_TXT_MCAST_IP);
	const char *multicast_ttl = pw_properties_get(txt, PWNZ_TXT_MCAST_TTL);
	FILE *f;
	char *args;
	size_t size;
	const char *child_mod;
	bool is_multicast = transport && spa_streq(transport, "multicast")
				&& multicast_ip != NULL;
	const char *net_addr = is_multicast ? multicast_ip : r->address;
	if (!t->is_sink_mode && !is_multicast && !request_port(t->card))
		return -ENOSPC;
	char *peer_host_safe = sanitize_for_node_name(t->card->peer_host);
	char *peer_node_safe = sanitize_for_node_name(peer_node);

	if ((f = open_memstream(&args, &size)) == NULL) {
		free(peer_host_safe);
		free(peer_node_safe);
		return -errno;
	}

	uint32_t ssrc = fnv1a_32(t->card->peer_host, peer_node);

	char pbuf[PTIME_BUF_LEN];
	spa_dtoa(pbuf, sizeof(pbuf), t->card->impl->ptime_ms);

	if (t->is_sink_mode) {
		child_mod = "libpipewire-module-rtp-sink";
		fprintf(f, "{ ");
		fprintf(f, "destination.ip = \"%s\" ", net_addr);
		fprintf(f, "destination.port = %u ", r->port);
		fprintf(f, "sess.latency.msec = %u ", t->card->impl->latency_ms);
		if (is_multicast && multicast_ttl)
			fprintf(f, "net.ttl = %s ", multicast_ttl);
		fprintf(f, "sess.media = \"%s\" ",
			spa_streq(codec, "opus") ? "opus" : "audio");
		fprintf(f, "audio.format = \"%s\" ", format);
		fprintf(f, "audio.rate = %s ", rate);
		fprintf(f, "audio.channels = %s ", channels);
		fprintf(f, "stream.props = { ");
		fprintf(f, "node.name = \"network.%s.%s\" ",
			peer_host_safe, peer_node_safe);
		fprintf(f, "node.description = \"Network: %s: %s\" ",
			t->card->peer_host, description);
		fprintf(f, "media.class = \"Audio/Sink\" ");
		fprintf(f, "node.network = true ");
		fprintf(f, "node.virtual = true ");
		/* Stop sending packets when no client is playing into the
		 * virtual sink — saves LAN bandwidth, matches PA-tunnel
		 * idle behaviour. Receiver pauses via stream.may-pause. */
		fprintf(f, "node.always-process = false ");
		/* PW assigns a driver clock to every Audio/Sink by default, so
		 * the rtp-sink process callback fires even with no client →
		 * silent packets flood the network. suspend-on-idle = true lets
		 * the session manager actually park the node and stop the driver
		 * tick after a brief idle period. */
		fprintf(f, "node.suspend-on-idle = true ");
		/* Don't let WP auto-link other monitors/fallbacks into us as
		 * passive sources — we should only push when a real client
		 * targets this sink. */
		fprintf(f, "node.passive = true ");
		fprintf(f, "node.dont-fallback = true ");
		fprintf(f, "rtp.ptime = %s ", pbuf);
		fprintf(f, "rtp.sender-ssrc = %u ", ssrc);
		fprintf(f, "} }");
	} else {
		child_mod = "libpipewire-module-rtp-source";
		/* Remember the exact node.name we hand to rtp-source so we can
		 * match the resulting global in the registry and listen for
		 * its state changes for on-demand request gating. */
		free(t->local_node_name);
		if (asprintf(&t->local_node_name, "network.%s.%s",
			     peer_host_safe, peer_node_safe) < 0)
			t->local_node_name = NULL;
		fprintf(f, "{ ");
		/* Bind the port we advertise in our request, not the remote
		 * card's placeholder port. PW 1.0 binds source.ip locally. */

		fprintf(f, "source.ip = \"%s\" ", is_multicast ? net_addr :
			(strchr(net_addr, ':') ? "::" : "0.0.0.0"));
		fprintf(f, "source.port = %u ", is_multicast ? r->port : t->card->req_port);
		fprintf(f, "sess.latency.msec = %u ", t->card->impl->latency_ms);
		fprintf(f, "sess.media = \"%s\" ",
			spa_streq(codec, "opus") ? "opus" : "audio");
		fprintf(f, "audio.format = \"%s\" ", format);
		fprintf(f, "audio.rate = %s ", rate);
		fprintf(f, "audio.channels = %s ", channels);
		fprintf(f, "stream.props = { ");
		fprintf(f, "node.name = \"network.%s.%s\" ",
			peer_host_safe, peer_node_safe);
		fprintf(f, "node.description = \"Network: %s: %s\" ",
			t->card->peer_host, description);
		fprintf(f, "media.class = \"Audio/Source\" ");
		fprintf(f, "node.network = true ");
		fprintf(f, "node.virtual = true ");
		fprintf(f, "stream.may-pause = true ");
		fprintf(f, "rtp.ptime = %s ", pbuf);
		fprintf(f, "} }");
	}
	fclose(f);

	pw_log_debug("loading %s: %s", child_mod, args);

	t->rtp_mod = pw_context_load_module(t->card->impl->context,
					    child_mod, args, NULL);
	free(args);
	free(peer_host_safe);
	free(peer_node_safe);

	if (t->rtp_mod == NULL) {
		pw_log_error("failed to load %s: %m", child_mod);
		return -EIO;
	}
	pw_impl_module_add_listener(t->rtp_mod, &t->rtp_mod_listener,
				    &rtp_mod_events, t);
	return 0;
}

/* -- Resolved card directions ----------------------------------------- */

static bool same_direction(const struct mdns_record *a, const struct mdns_record *b)
{
	return spa_streq(pw_properties_get(a->txt, PWNZ_TXT_HOST), pw_properties_get(b->txt, PWNZ_TXT_HOST)) &&
	       spa_streq(pw_properties_get(a->txt, PWNZ_TXT_CARD_NAME), pw_properties_get(b->txt, PWNZ_TXT_CARD_NAME)) &&
	       spa_streq(pw_properties_get(a->txt, PWNZ_TXT_MODE), pw_properties_get(b->txt, PWNZ_TXT_MODE));
}

static void direction_changed(void *data, const struct mdns_record *old,
			      const struct mdns_record *current)
{
	struct impl *impl = data;
	struct tunnel *t;
	if (old) {
		spa_list_for_each(t, &impl->tunnels, impl_link) {
			if (t->record != old)
				continue;
			if (!current || !pw_properties_get(current->txt, PWNZ_TXT_NODE_NAME)) {
				tunnel_free(t);
				return;
			}
			pw_log_info("updating '%s' %s:%u -> %s:%u", current->name,
				    old->address, old->port, current->address, current->port);
			unload_local_endpoint(t);
			t->record = current;
			tunnel_set_loaded(t, tunnel_wanted(t));
			card_update_request(t->card);
			return;
		}
	}
	if (!current)
		return;

	const struct pw_properties *txt = current->txt;
	const char *mode = pw_properties_get(txt, PWNZ_TXT_MODE);
	const char *peer_host = pw_properties_get(txt, PWNZ_TXT_HOST);
	const char *peer_card_name = pw_properties_get(txt, PWNZ_TXT_CARD_NAME);
	bool is_sink_mode = spa_streq(mode, "sink");
	if (!peer_host || !peer_card_name || !pw_properties_get(txt, PWNZ_TXT_NODE_NAME) ||
	    !(is_sink_mode ? impl->discover_sink : spa_streq(mode, "source") && impl->discover_source))
		return;

	struct peer_card *card = find_card(impl, peer_host, peer_card_name);
	bool card_is_new = (card == NULL);
	t = calloc(1, sizeof(*t));
	if (!t)
		return;
	if (card_is_new) {
		card = calloc(1, sizeof(*card));
		if (!card) {
			free(t);
			return;
		}
		card->impl = impl;
		card->peer_host = strdup(peer_host);
		card->card_name = strdup(peer_card_name);
		card->description = strdup(pw_properties_get(txt, PWNZ_TXT_DESCRIPTION) ?: peer_card_name);
		spa_list_init(&card->tunnels);
		spa_list_append(&impl->cards, &card->link);
	}
	t->card = card;
	t->record = current;
	t->is_sink_mode = is_sink_mode;
	spa_list_append(&impl->tunnels, &t->impl_link);
	spa_list_append(&card->tunnels, &t->link);
	card->available_dirs |= is_sink_mode ? PEER_DIR_OUTPUT : PEER_DIR_INPUT;

	if (card_is_new) {
		char node_name[256];
		char *peer_host_safe = sanitize_for_node_name(card->peer_host);
		char *card_safe = sanitize_for_node_name(card->card_name);
		snprintf(node_name, sizeof(node_name), "network.%s.%s",
			 peer_host_safe ? peer_host_safe : card->peer_host,
			 card_safe ? card_safe : card->card_name);
		free(peer_host_safe);
		free(card_safe);

		char description[512];
		snprintf(description, sizeof(description), "Network: %s: %s",
			 card->peer_host, card->description);

		struct peer_device_info pdi = {
			.node_name        = node_name,
			.node_description = description,
			.peer_host        = card->peer_host,
			.available_dirs   = card->available_dirs,
			.default_dirs     = card_desired_dirs(card),
		};
		card->device = peer_device_new(impl->context, &pdi,
					       card_profile_cb, card);
		if (card->device == NULL)
			pw_log_warn("peer_device_new failed for card '%s/%s': %m",
				    card->peer_host, card->card_name);
	} else if (card->device) {
		peer_device_set_available_dirs(card->device, card->available_dirs);
		card_apply_state(card);
	}
	tunnel_set_loaded(t, tunnel_wanted(t));
	card_update_request(card);
}

static void tunnel_free(struct tunnel *t)
{
	struct peer_card *card = t->card;
	card->available_dirs &= ~(t->is_sink_mode ? PEER_DIR_OUTPUT : PEER_DIR_INPUT);
	spa_list_remove(&t->link);
	spa_list_remove(&t->impl_link);
	unload_local_endpoint(t);
	free(t);
	if (spa_list_is_empty(&card->tunnels)) {
		peer_card_free(card);
	} else {
		peer_device_set_available_dirs(card->device, card->available_dirs);
		card_update_request(card);
	}
}

static void peer_card_free(struct peer_card *c)
{
	card_cancel_withdraw_timer(c);
	card_withdraw_request(c);
	peer_device_destroy(c->device);
	spa_list_remove(&c->link);
	free(c->peer_host);
	free(c->card_name);
	free(c->description);
	free(c);
}

static void avahi_running(void *data, bool running)
{
	struct impl *impl = data;
	struct peer_card *c;
	spa_list_for_each(c, &impl->cards, link) {
		if (running)
			card_update_request(c);
		else
			card_withdraw_request(c);
	}
}

static const struct mdns_events mdns_events = {
	.same = same_direction,
	.changed = direction_changed,
	.running = avahi_running,
};

/* -- metadata events -------------------------------------------------- */

/* (no longer needed — metadata path acts on peer_card via find_card) */

static int meta_property(void *data, uint32_t subject,
			 const char *key, const char *type SPA_UNUSED,
			 const char *value)
{
	struct impl *impl = data;

	if (subject != PW_ID_CORE || key == NULL)
		return 0;
	if (strncmp(key, PWNZ_META_PREFIX, sizeof(PWNZ_META_PREFIX) - 1) != 0)
		return 0;
	const char *tail = key + sizeof(PWNZ_META_PREFIX) - 1;
	size_t tail_len = strlen(tail);

	bool is_profile_key;
	size_t suf_len;
	if (tail_len >= sizeof(PWNZ_META_SUFFIX_PROF) - 1 &&
	    strcmp(tail + tail_len - (sizeof(PWNZ_META_SUFFIX_PROF) - 1),
		   PWNZ_META_SUFFIX_PROF) == 0) {
		is_profile_key = true;
		suf_len = sizeof(PWNZ_META_SUFFIX_PROF) - 1;
	} else if (tail_len >= sizeof(PWNZ_META_SUFFIX_EN) - 1 &&
		   strcmp(tail + tail_len - (sizeof(PWNZ_META_SUFFIX_EN) - 1),
			  PWNZ_META_SUFFIX_EN) == 0) {
		is_profile_key = false;
		suf_len = sizeof(PWNZ_META_SUFFIX_EN) - 1;
	} else {
		return 0;
	}

	size_t kt_len = tail_len - suf_len;
	char *kt = strndup(tail, kt_len);
	if (kt == NULL)
		return -ENOMEM;
	char *dot = strchr(kt, '.');
	if (dot == NULL) { free(kt); return 0; }

	struct meta_entry *e = meta_find(impl, kt);

	if (is_profile_key) {
		if (value == NULL) {
			if (e && e->profile_set) {
				pw_log_info("metadata profile cleared: %s", kt);
				e->profile_set = false;
				free(e->profile_str);
				e->profile_str = NULL;
			}
		} else {
			if (e == NULL) {
				e = calloc(1, sizeof(*e));
				if (e == NULL) { free(kt); return -ENOMEM; }
				e->key_tail = strdup(kt);
				spa_list_append(&impl->meta_entries, &e->link);
			}
			free(e->profile_str);
			e->profile_str = strdup(value);
			e->profile_set = true;
			pw_log_info("metadata profile: %s = %s", kt, value);
		}
	} else {
		if (value == NULL) {
			if (e && e->enabled_set) {
				pw_log_info("metadata enabled cleared: %s", kt);
				e->enabled_set = false;
			}
		} else {
			if (e == NULL) {
				e = calloc(1, sizeof(*e));
				if (e == NULL) { free(kt); return -ENOMEM; }
				e->key_tail = strdup(kt);
				spa_list_append(&impl->meta_entries, &e->link);
			}
			e->enabled_set = true;
			e->enabled = spa_atob(value);
			pw_log_info("metadata enabled: %s = %s", kt,
				    e->enabled ? "true" : "false");
		}
	}

	if (e && !e->enabled_set && !e->profile_set)
		meta_entry_free(e);

	*dot = '\0';
	const char *peer_host = kt;
	const char *card_name = dot + 1;
	struct peer_card *c = find_card(impl, peer_host, card_name);
	if (c)
		card_apply_state(c);

	free(kt);
	return 0;
}

static const struct pw_metadata_events metadata_events = {
	PW_VERSION_METADATA_EVENTS,
	.property = meta_property,
};

/* -- pw registry / core listener ------------------------------------- */

static void registry_global(void *data,
			    uint32_t id,
			    uint32_t permissions SPA_UNUSED,
			    const char *type,
			    uint32_t version SPA_UNUSED,
			    const struct spa_dict *props)
{
	struct impl *impl = data;

	/* On-demand input: when our virtual mic node appears in the registry,
	 * grab its in-process pw_impl_node and listen for state changes so
	 * we can gate the back-channel Avahi request on whether a local app
	 * is actively consuming audio. */
	if (impl->source_on_demand && props != NULL &&
	    spa_streq(type, PW_TYPE_INTERFACE_Node)) {
		const char *nn = spa_dict_lookup(props, PW_KEY_NODE_NAME);
		if (nn != NULL) {
			struct tunnel *t;
			spa_list_for_each(t, &impl->tunnels, impl_link) {
				if (t->is_sink_mode)
					continue;
				if (t->local_node != NULL)
					continue;
				if (t->local_node_name == NULL)
					continue;
				if (!spa_streq(t->local_node_name, nn))
					continue;
				struct pw_global *g =
					pw_context_find_global(impl->context, id);
				if (g == NULL)
					break;
				if (!spa_streq(pw_global_get_type(g),
					       PW_TYPE_INTERFACE_Node))
					break;
				void *obj = pw_global_get_object(g);
				if (obj == NULL)
					break;
				t->local_node = obj;
				t->local_node_id = id;
				pw_impl_node_add_listener(t->local_node,
							  &t->local_node_listener,
							  &local_node_events, t);
				const struct pw_node_info *info =
					pw_impl_node_get_info(t->local_node);
				if (info)
					t->local_node_running =
					   (info->state == PW_NODE_STATE_RUNNING);
				pw_log_info("on-demand: bound '%s' id=%u state=%s",
					    nn, id,
					    info ? pw_node_state_as_string(info->state)
					         : "?");
				if (t->local_node_running && t->card)
					card_update_request(t->card);
				break;
			}
		}
	}

	if (!spa_streq(type, PW_TYPE_INTERFACE_Metadata) || props == NULL)
		return;
	if (impl->metadata != NULL)
		return;
	if (!spa_streq(spa_dict_lookup(props, "metadata.name"), "default"))
		return;

	impl->metadata = pw_registry_bind(impl->registry, id, type,
					  PW_VERSION_METADATA, 0);
	if (impl->metadata == NULL)
		return;
	impl->metadata_id = id;
	pw_metadata_add_listener((struct pw_metadata *) impl->metadata,
				 &impl->metadata_listener,
				 &metadata_events, impl);
	pw_log_info("bound default metadata id=%u", id);
}

static void registry_global_remove(void *data, uint32_t id)
{
	struct impl *impl = data;
	if (id != impl->metadata_id || impl->metadata == NULL)
		return;
	pw_log_info("default metadata gone");
	spa_hook_remove(&impl->metadata_listener);
	pw_proxy_destroy(impl->metadata);
	impl->metadata = NULL;
	impl->metadata_id = SPA_ID_INVALID;
}

static const struct pw_registry_events registry_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = registry_global,
	.global_remove = registry_global_remove,
};

static void on_core_error(void *data, uint32_t id, int seq, int res,
			  const char *message)
{
	struct impl *impl = data;
	pw_log_error("core error id:%u seq:%d res:%d: %s", id, seq, res, message);
	if (id == PW_ID_CORE && res == -EPIPE)
		pw_impl_module_schedule_destroy(impl->module);
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.error = on_core_error,
};

static void on_core_proxy_destroy(void *data)
{
	struct impl *impl = data;
	spa_hook_remove(&impl->core_proxy_listener);
	impl->core = NULL;
	pw_impl_module_schedule_destroy(impl->module);
}

static const struct pw_proxy_events core_proxy_events = {
	PW_VERSION_PROXY_EVENTS,
	.destroy = on_core_proxy_destroy,
};

/* -- module lifecycle ------------------------------------------------- */

static void impl_free(struct impl *impl)
{
	struct meta_entry *e;

	mdns_stop(&impl->mdns);
	spa_list_consume(e, &impl->meta_entries, link)
		meta_entry_free(e);

	if (impl->metadata) {
		spa_hook_remove(&impl->metadata_listener);
		pw_proxy_destroy(impl->metadata);
		impl->metadata = NULL;
	}
	if (impl->registry) {
		spa_hook_remove(&impl->registry_listener);
		pw_proxy_destroy((struct pw_proxy *) impl->registry);
	}
	if (impl->core) {
		spa_hook_remove(&impl->core_listener);
		spa_hook_remove(&impl->core_proxy_listener);
		pw_core_disconnect(impl->core);
	}

	pw_properties_free(impl->props);
	free(impl);
}

static void module_destroy(void *data)
{
	struct impl *impl = data;
	spa_hook_remove(&impl->module_listener);
	impl_free(impl);
}

static const struct pw_impl_module_events module_events = {
	PW_VERSION_IMPL_MODULE_EVENTS,
	.destroy = module_destroy,
};

SPA_EXPORT
int pipewire__module_init(struct pw_impl_module *module, const char *args)
{
	struct pw_context *context = pw_impl_module_get_context(module);
	struct impl *impl;
	struct pw_properties *props;
	int res;

	PW_LOG_TOPIC_INIT(mod_topic);

	impl = calloc(1, sizeof(*impl));
	if (impl == NULL)
		return -errno;

	if (args == NULL)
		args = "";

	props = pw_properties_new_string(args);
	if (props == NULL) {
		res = -errno;
		free(impl);
		return res;
	}

	impl->module = module;
	impl->context = context;
	impl->props = props;
	impl->metadata_id = SPA_ID_INVALID;
	impl->loop = pw_context_get_main_loop(context);
	spa_list_init(&impl->tunnels);
	spa_list_init(&impl->cards);
	spa_list_init(&impl->meta_entries);

	if (gethostname(impl->host_name, sizeof(impl->host_name)) < 0)
		snprintf(impl->host_name, sizeof(impl->host_name), "pipewire");
	impl->host_name[sizeof(impl->host_name) - 1] = '\0';

	impl->discover_sink     = pw_properties_get_bool(props, "discover.sink",   true);
	impl->discover_source   = pw_properties_get_bool(props, "discover.source", false);
	impl->discover_local    = pw_properties_get_bool(props, "discover.local",  false);
	impl->source_on_demand  = pw_properties_get_bool(props,
						"discover.source-on-demand", true);

	impl->latency_ms = pw_properties_get_uint32(props,
					"discover.latency.msec", PWNZ_DEFAULT_LATENCY_MS);
	const char *pt = pw_properties_get(props, "discover.ptime.msec");
	impl->ptime_ms = pt ? atof(pt) : PWNZ_DEFAULT_PTIME_MS;
	if (impl->ptime_ms <= 0)
		impl->ptime_ms = PWNZ_DEFAULT_PTIME_MS;

	const char *proto_str = pw_properties_get(props, "discover.protocol");
	if (proto_str == NULL || spa_streq(proto_str, "ipv4"))
		impl->discover_protocol = AVAHI_PROTO_INET;
	else if (spa_streq(proto_str, "ipv6"))
		impl->discover_protocol = AVAHI_PROTO_INET6;
	else
		impl->discover_protocol = AVAHI_PROTO_UNSPEC;

	pw_log_info("discover.sink=%d discover.source=%d discover.local=%d "
		    "source-on-demand=%d protocol=%s",
		    impl->discover_sink, impl->discover_source, impl->discover_local,
		    impl->source_on_demand,
		    proto_str ? proto_str : "ipv4");

	pw_impl_module_add_listener(module, &impl->module_listener,
				    &module_events, impl);
	pw_impl_module_update_properties(module, &SPA_DICT_INIT_ARRAY(module_props));

	/* Connect to PW + bind default metadata so we can listen for
	 * per-peer toggle keys (pipewire-rtp-zeroconf.discover.*.enabled).
	 * Failures here are non-fatal — the module still works without
	 * runtime toggle support. */
	impl->core = pw_context_connect(context, NULL, 0);
	if (impl->core != NULL) {
		pw_proxy_add_listener((struct pw_proxy *) impl->core,
				      &impl->core_proxy_listener,
				      &core_proxy_events, impl);
		pw_core_add_listener(impl->core, &impl->core_listener,
				     &core_events, impl);
		impl->registry = pw_core_get_registry(impl->core,
						      PW_VERSION_REGISTRY, 0);
		if (impl->registry != NULL)
			pw_registry_add_listener(impl->registry,
						 &impl->registry_listener,
						 &registry_events, impl);
	} else {
		pw_log_warn("pw_context_connect failed: %m — metadata toggles disabled");
	}

	res = mdns_start(&impl->mdns, impl->loop, PWNZ_SERVICE_TYPE,
			 impl->discover_protocol, impl->discover_local, &mdns_events, impl);
	if (res < 0)
		goto error;

	return 0;

error:
	spa_hook_remove(&impl->module_listener);
	impl_free(impl);
	return res;
}

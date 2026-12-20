/* SPDX-License-Identifier: MIT */
#include <avahi-common/error.h>
#include <avahi-common/malloc.h>

#include "avahi-poll.h"
#include "common.h"
#include "mdns.h"

struct path {
	struct spa_list link;
	struct mdns *mdns;
	AvahiIfIndex interface;
	AvahiProtocol protocol;
	char *name, *domain;
	AvahiServiceResolver *resolver;
	struct spa_source *retry;
	struct mdns_record *record, *pending;
	struct spa_source *update_timer;
	bool selected;
};

void retry_cancel(struct pw_loop *loop, struct spa_source **timer)
{
	if (*timer) {
		pw_loop_destroy_source(loop, *timer);
		*timer = NULL;
	}
}

void retry_arm(struct pw_loop *loop, struct spa_source **timer,
	       spa_source_timer_func_t callback, void *data)
{
	struct timespec delay = { .tv_sec = 2 };
	if (*timer)
		return;
	*timer = pw_loop_add_timer(loop, callback, data);
	if (!*timer || pw_loop_update_timer(loop, *timer, &delay, NULL, false) < 0) {
		pw_log_error("failed to schedule retry");
		retry_cancel(loop, timer);
	}
}

static bool unchanged(const struct mdns_record *a, const struct mdns_record *b)
{
	const struct spa_dict_item *item;
	if (!a || !b || a->port != b->port || !spa_streq(a->address, b->address) ||
	    a->txt->dict.n_items != b->txt->dict.n_items)
		return false;
	spa_dict_for_each(item, &a->txt->dict)
		if (!spa_streq(item->value, pw_properties_get(b->txt, item->key)))
			return false;
	return true;
}

static void record_free(struct mdns_record *r)
{
	if (r) {
		pw_properties_free(r->txt);
		free(r->name);
		free(r);
	}
}

/* Keep one active path per logical service, with the others ready for
 * failover. A REMOVE on an unused interface must not drop a working node. */
static void path_update(struct path *p, struct mdns_record *next)
{
	struct mdns *m = p->mdns;
	struct mdns_record *old = p->record;
	struct path *other;
	if (unchanged(old, next)) {
		record_free(next);
		return;
	}
	p->record = next;
	if (p->selected && next && m->events->same(old, next)) {
		m->events->changed(m->data, old, next);
	} else {
		if (p->selected) {
			p->selected = false;
			struct mdns_record *replacement = NULL;
			spa_list_for_each(other, &m->paths, link) {
				if (other != p && other->record && m->events->same(old, other->record)) {
					other->selected = true;
					replacement = other->record;
					break;
				}
			}
			m->events->changed(m->data, old, replacement);
		}
		if (next) {
			spa_list_for_each(other, &m->paths, link)
				if (other->selected && m->events->same(next, other->record))
					goto done;
			p->selected = true;
			m->events->changed(m->data, NULL, next);
		}
	}
done:
	record_free(old);
}

static void resolve(void *data, uint64_t expirations SPA_UNUSED);

static void apply_update(void *data, uint64_t expirations SPA_UNUSED)
{
	struct path *p = data;
	struct mdns_record *next = p->pending;
	p->pending = NULL;
	retry_cancel(p->mdns->loop, &p->update_timer);
	path_update(p, next);
}

static void resolved(AvahiServiceResolver *resolver, AvahiIfIndex interface SPA_UNUSED,
		     AvahiProtocol protocol SPA_UNUSED, AvahiResolverEvent event,
		     const char *name, const char *type SPA_UNUSED, const char *domain SPA_UNUSED,
		     const char *host, const AvahiAddress *address, uint16_t port,
		     AvahiStringList *txt, AvahiLookupResultFlags flags SPA_UNUSED, void *data)
{
	struct path *p = data;
	if (event != AVAHI_RESOLVER_FOUND) {
		pw_log_warn("resolve '%s' failed, retrying", p->name);
		avahi_service_resolver_free(resolver);
		p->resolver = NULL;
		retry_arm(p->mdns->loop, &p->retry, resolve, p);
		return;
	}
	struct mdns_record *r = calloc(1, sizeof(*r));
	if (!r)
		return;
	r->name = strdup(name);
	r->txt = pw_properties_new(NULL, NULL);
	if (!r->name || !r->txt) {
		record_free(r);
		return;
	}
	r->port = port;
	avahi_address_snprint(r->address, sizeof(r->address), address);
	for (; txt; txt = txt->next) {
		char *key = NULL, *value = NULL;
		if (avahi_string_list_get_pair(txt, &key, &value, NULL) == 0 && value)
			pw_properties_set(r->txt, key, value);
		avahi_free(key);
		avahi_free(value);
	}
	if (!pw_properties_get(r->txt, PWNZ_TXT_HOST))
		pw_properties_set(r->txt, PWNZ_TXT_HOST, host);
	if (!pw_properties_get(r->txt, PWNZ_TXT_CARD_NAME))
		pw_properties_set(r->txt, PWNZ_TXT_CARD_NAME,
				  pw_properties_get(r->txt, PWNZ_TXT_NODE_NAME));
	/* Keep the resolver alive. Avahi can coalesce REMOVE + NEW across
	 * a fast reboot and deliver only an updated SRV, address or TXT.
	 * SRV and TXT may arrive in separate callbacks a few ms apart. */
	if (!p->record) {
		path_update(p, r);
		return;
	}
	record_free(p->pending);
	p->pending = r;
	if (!p->update_timer) {
		struct timespec delay = { .tv_nsec = 100000000 };
		p->update_timer = pw_loop_add_timer(p->mdns->loop, apply_update, p);
		if (!p->update_timer ||
		    pw_loop_update_timer(p->mdns->loop, p->update_timer, &delay, NULL, false) < 0)
			apply_update(p, 0);
	}
}

static void resolve(void *data, uint64_t expirations SPA_UNUSED)
{
	struct path *p = data;
	struct mdns *m = p->mdns;
	retry_cancel(m->loop, &p->retry);
	p->resolver = avahi_service_resolver_new(m->client, p->interface, p->protocol,
			p->name, m->type, p->domain, m->protocol, 0, resolved, p);
	if (!p->resolver)
		retry_arm(m->loop, &p->retry, resolve, p);
}

static void path_free(struct path *p)
{
	retry_cancel(p->mdns->loop, &p->retry);
	retry_cancel(p->mdns->loop, &p->update_timer);
	record_free(p->pending);
	if (p->resolver)
		avahi_service_resolver_free(p->resolver);
	spa_list_remove(&p->link);
	record_free(p->record);
	free(p->name);
	free(p->domain);
	free(p);
}

static void reconnect(void *data, uint64_t expirations SPA_UNUSED);

static void browse(AvahiServiceBrowser *browser SPA_UNUSED, AvahiIfIndex interface,
		   AvahiProtocol protocol, AvahiBrowserEvent event, const char *name,
		   const char *type SPA_UNUSED, const char *domain,
		   AvahiLookupResultFlags flags, void *data)
{
	struct mdns *m = data;
	struct path *p;
	if (event == AVAHI_BROWSER_FAILURE) {
		pw_log_warn("browser '%s' failed, reconnecting", m->type);
		retry_arm(m->loop, &m->retry, reconnect, m);
		return;
	}
	if (event != AVAHI_BROWSER_NEW && event != AVAHI_BROWSER_REMOVE)
		return;
	spa_list_for_each(p, &m->paths, link) {
		if (p->interface != interface || p->protocol != protocol ||
		    !spa_streq(p->name, name) || !spa_streq(p->domain, domain))
			continue;
		if (event == AVAHI_BROWSER_REMOVE) {
			path_update(p, NULL);
			path_free(p);
		}
		return;
	}
	if (event != AVAHI_BROWSER_NEW || (!m->local && (flags & AVAHI_LOOKUP_RESULT_LOCAL)))
		return;
	p = calloc(1, sizeof(*p));
	if (!p)
		return;
	p->mdns = m;
	p->interface = interface;
	p->protocol = protocol;
	p->name = strdup(name);
	p->domain = strdup(domain);
	spa_list_append(&m->paths, &p->link);
	if (!p->name || !p->domain) {
		path_free(p);
		return;
	}
	resolve(p, 0);
}

static void client_state(AvahiClient *client, AvahiClientState state, void *data)
{
	struct mdns *m = data;
	m->client = client; /* callback can run inside avahi_client_new */
	switch (state) {
	case AVAHI_CLIENT_S_RUNNING:
		m->events->running(m->data, true);
		if (!m->browser)
			m->browser = avahi_service_browser_new(client, AVAHI_IF_UNSPEC,
					m->protocol, m->type, NULL, 0, browse, m);
		if (!m->browser)
			retry_arm(m->loop, &m->retry, reconnect, m);
		break;
	case AVAHI_CLIENT_S_REGISTERING:
	case AVAHI_CLIENT_S_COLLISION:
		m->events->running(m->data, false);
		break;
	case AVAHI_CLIENT_FAILURE:
		pw_log_warn("Avahi failure: %s, reconnecting",
			    avahi_strerror(avahi_client_errno(client)));
		/* Never replace a client from its own synchronous callback. */
		retry_arm(m->loop, &m->retry, reconnect, m);
		break;
	case AVAHI_CLIENT_CONNECTING:
		break;
	}
}

static void disconnect_client(struct mdns *m)
{
	struct path *p;
	if (!m->client)
		return;
	m->events->running(m->data, false);
	if (m->browser) {
		avahi_service_browser_free(m->browser);
		m->browser = NULL;
	}
	spa_list_consume(p, &m->paths, link) {
		if (p->selected)
			m->events->changed(m->data, p->record, NULL);
		path_free(p);
	}
	avahi_client_free(m->client);
	m->client = NULL;
}

static void reconnect(void *data, uint64_t expirations SPA_UNUSED)
{
	struct mdns *m = data;
	int err;
	retry_cancel(m->loop, &m->retry);
	disconnect_client(m);
	m->client = avahi_client_new(m->poll, AVAHI_CLIENT_NO_FAIL, client_state, m, &err);
	if (!m->client) {
		pw_log_warn("Avahi unavailable: %s, retrying", avahi_strerror(err));
		retry_arm(m->loop, &m->retry, reconnect, m);
	}
}

int mdns_start(struct mdns *m, struct pw_loop *loop, const char *type,
	       AvahiProtocol protocol, bool local,
	       const struct mdns_events *events, void *data)
{
	m->loop = loop;
	m->poll = pw_avahi_poll_new(loop);
	if (!m->poll)
		return -ENOMEM;
	m->type = type;
	m->protocol = protocol;
	m->local = local;
	m->events = events;
	m->data = data;
	spa_list_init(&m->paths);
	reconnect(m, 0);
	return 0;
}

void mdns_stop(struct mdns *m)
{
	retry_cancel(m->loop, &m->retry);
	disconnect_client(m);
	if (m->poll)
		pw_avahi_poll_free(m->poll);
}

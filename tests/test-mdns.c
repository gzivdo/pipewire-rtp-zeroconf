/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include <assert.h>
#include <avahi-common/timeval.h>

#include "avahi-poll.h"
#include "common.h"
#include "mdns.h"

/* Drive the Avahi callbacks without a running D-Bus or network. Use a
 * real PipeWire loop for deferred updates, cancellation and timeouts. */
static AvahiServiceBrowserCallback browser_cb;
static AvahiServiceResolverCallback resolver_cb;
static void *paths[3];
static unsigned client_count;
static unsigned changes;
static const struct mdns_record *selected;

AvahiClient *avahi_client_new(const AvahiPoll *poll SPA_UNUSED, AvahiClientFlags flags SPA_UNUSED,
			      AvahiClientCallback cb, void *data, int *error SPA_UNUSED)
{
	AvahiClient *client = (AvahiClient *)data;
	client_count++;
	cb(client, AVAHI_CLIENT_S_RUNNING, data);
	return client;
}

void avahi_client_free(AvahiClient *client SPA_UNUSED)
{
	assert(client_count == 1);
	client_count--;
}

AvahiServiceBrowser *avahi_service_browser_new(AvahiClient *client SPA_UNUSED,
		AvahiIfIndex interface SPA_UNUSED, AvahiProtocol protocol SPA_UNUSED,
		const char *type SPA_UNUSED, const char *domain SPA_UNUSED,
		AvahiLookupFlags flags SPA_UNUSED, AvahiServiceBrowserCallback cb, void *data)
{
	browser_cb = cb;
	return (AvahiServiceBrowser *)data;
}

int avahi_service_browser_free(AvahiServiceBrowser *browser SPA_UNUSED)
{
	browser_cb = NULL;
	return 0;
}

AvahiServiceResolver *avahi_service_resolver_new(AvahiClient *client SPA_UNUSED,
		AvahiIfIndex interface, AvahiProtocol protocol SPA_UNUSED,
		const char *name SPA_UNUSED, const char *type SPA_UNUSED, const char *domain SPA_UNUSED,
		AvahiProtocol aprotocol SPA_UNUSED, AvahiLookupFlags flags SPA_UNUSED,
		AvahiServiceResolverCallback cb, void *data)
{
	assert(!paths[interface]);
	resolver_cb = cb;
	paths[interface] = data;
	return (AvahiServiceResolver *)&paths[interface];
}

int avahi_service_resolver_free(AvahiServiceResolver *resolver)
{
	void **slot = (void **)resolver;
	assert(*slot);
	*slot = NULL;
	return 0;
}

static void event(struct mdns *m, int iface, AvahiBrowserEvent ev)
{
	browser_cb(m->browser, iface, AVAHI_PROTO_INET, ev, "speaker", m->type, "local", 0, m);
}

static void announce(int iface, const char *session, uint16_t port)
{
	AvahiAddress addr;
	assert(paths[iface]);
	assert(avahi_address_parse(iface == 1 ? "192.0.2.1" : "192.0.2.2", AVAHI_PROTO_INET, &addr));
	AvahiStringList *txt = avahi_string_list_add_pair(NULL, PWNZ_TXT_SESSION, session);
	resolver_cb((AvahiServiceResolver *)&paths[iface], iface, AVAHI_PROTO_INET,
		    AVAHI_RESOLVER_FOUND, "speaker", PWNZ_SERVICE_TYPE, "local",
		    "peer.local", &addr, port, txt, 0, paths[iface]);
	avahi_string_list_free(txt);
}

static bool same(const struct mdns_record *a, const struct mdns_record *b)
{
	return spa_streq(a->name, b->name);
}

static void changed(void *data SPA_UNUSED, const struct mdns_record *old,
		    const struct mdns_record *current)
{
	assert(selected == old);
	changes++;
	selected = current;
}

static void running(void *data SPA_UNUSED, bool active SPA_UNUSED) {}

static void timeout(AvahiTimeout *t SPA_UNUSED, void *data)
{
	(*(unsigned *)data)++;
}

int main(void)
{
	struct mdns m = {0};
	struct mdns_events events = { same, changed, running };
	struct timeval tv;
	unsigned fired = 0;
	pw_init(NULL, NULL);
	struct pw_loop *loop = pw_loop_new(NULL);
	assert(loop);
	pw_loop_enter(loop);
	assert(mdns_start(&m, loop, PWNZ_SERVICE_TYPE, AVAHI_PROTO_INET, false, &events, NULL) == 0);

	avahi_elapse_time(&tv, 10, 0);
	AvahiTimeout *timer = m.poll->timeout_new(m.poll, &tv, timeout, &fired);
	assert(timer);
	assert(pw_loop_iterate(loop, 1000) >= 0);
	assert(fired == 1);
	m.poll->timeout_update(timer, &tv); /* already expired */
	assert(pw_loop_iterate(loop, 1000) >= 0);
	assert(fired == 2);
	m.poll->timeout_free(timer);

	event(&m, 1, AVAHI_BROWSER_NEW);
	announce(1, "first", 46000);
	event(&m, 1, AVAHI_BROWSER_NEW);
	event(&m, 2, AVAHI_BROWSER_NEW);
	announce(2, "first", 46000);
	event(&m, 2, AVAHI_BROWSER_REMOVE);
	assert(changes == 1 && selected->port == 46000);

	/* No REMOVE on reboot. Separate SRV and TXT callbacks should cause
	 * only one refresh, including when just the session changes. */
	announce(1, "first", 46009);
	announce(1, "second", 46009);
	assert(pw_loop_iterate(loop, 1000) >= 0);
	assert(changes == 2 && selected->port == 46009);
	assert(spa_streq(pw_properties_get(selected->txt, PWNZ_TXT_SESSION), "second"));
	announce(1, "second", 46009);
	assert(pw_loop_iterate(loop, 1000) >= 0 && changes == 2);
	announce(1, "third", 46009);
	assert(pw_loop_iterate(loop, 1000) >= 0 && changes == 3);

	event(&m, 2, AVAHI_BROWSER_NEW);
	announce(2, "third", 46009);
	announce(1, "pending", 46010);
	event(&m, 1, AVAHI_BROWSER_REMOVE);
	assert(!paths[1] && changes == 4 && spa_streq(selected->address, "192.0.2.2"));
	event(&m, 2, AVAHI_BROWSER_REMOVE);
	assert(!selected && changes == 5);

	event(&m, 1, AVAHI_BROWSER_NEW);
	event(&m, 1, AVAHI_BROWSER_REMOVE); /* removed before first resolution */
	assert(!paths[1]);
	event(&m, 2, AVAHI_BROWSER_NEW);
	announce(2, "last", 46001);
	event(&m, 2, AVAHI_BROWSER_FAILURE);
	assert(m.retry);
	assert(pw_loop_iterate(loop, 4000) >= 0);
	assert(!selected && !paths[2] && !m.retry && browser_cb && client_count == 1);
	mdns_stop(&m);
	assert(!client_count && !browser_cb);
	pw_loop_leave(loop);
	pw_loop_destroy(loop);
	pw_deinit();
	return 0;
}

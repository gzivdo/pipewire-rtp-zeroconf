/* SPDX-License-Identifier: MIT
 *
 * AvahiPoll → PipeWire loop adapter. Uses only the pw_loop_add_timer /
 * pw_loop_add_io API so it builds on PipeWire 1.0 (Ubuntu 24.04) as well
 * as 1.2+ (where pw_timer_queue exists).
 *
 * Adapted from upstream pipewire 1.0.5
 * (src/modules/module-zeroconf-discover/avahi-poll.c).
 */

#include <pipewire/pipewire.h>
#include <avahi-common/timeval.h>

#include "avahi-poll.h"

struct impl {
	AvahiPoll api;
	struct pw_loop *loop;
};

struct AvahiWatch {
	struct impl *impl;
	struct spa_source *source;
	AvahiWatchEvent events;
	AvahiWatchCallback callback;
	void *userdata;
	unsigned int dispatching;
};

struct AvahiTimeout {
	struct impl *impl;
	struct spa_source *source;
	AvahiTimeoutCallback callback;
	void *userdata;
};

static AvahiWatchEvent from_pw_events(uint32_t mask)
{
	return (mask & SPA_IO_IN  ? AVAHI_WATCH_IN  : 0) |
	       (mask & SPA_IO_OUT ? AVAHI_WATCH_OUT : 0) |
	       (mask & SPA_IO_ERR ? AVAHI_WATCH_ERR : 0) |
	       (mask & SPA_IO_HUP ? AVAHI_WATCH_HUP : 0);
}

static uint32_t to_pw_events(AvahiWatchEvent e)
{
	return (e & AVAHI_WATCH_IN  ? SPA_IO_IN  : 0) |
	       (e & AVAHI_WATCH_OUT ? SPA_IO_OUT : 0) |
	       (e & AVAHI_WATCH_ERR ? SPA_IO_ERR : 0) |
	       (e & AVAHI_WATCH_HUP ? SPA_IO_HUP : 0);
}

static void watch_callback(void *data, int fd, uint32_t mask)
{
	(void) fd;
	AvahiWatch *w = data;

	w->dispatching += 1;
	w->events = from_pw_events(mask);
	w->callback(w, fd, w->events, w->userdata);
	w->events = 0;

	if (--w->dispatching == 0 && !w->source)
		free(w);
}

static AvahiWatch *watch_new(const AvahiPoll *api, int fd, AvahiWatchEvent event,
			     AvahiWatchCallback callback, void *userdata)
{
	struct impl *impl = api->userdata;
	AvahiWatch *w = calloc(1, sizeof(*w));
	if (w == NULL)
		return NULL;
	w->impl = impl;
	w->events = 0;
	w->callback = callback;
	w->userdata = userdata;
	w->source = pw_loop_add_io(impl->loop, fd, to_pw_events(event),
				   false, watch_callback, w);
	if (w->source == NULL) {
		free(w);
		return NULL;
	}
	return w;
}

static void watch_update(AvahiWatch *w, AvahiWatchEvent event)
{
	pw_loop_update_io(w->impl->loop, w->source, to_pw_events(event));
}

static AvahiWatchEvent watch_get_events(AvahiWatch *w)
{
	return w->events;
}

static void watch_free(AvahiWatch *w)
{
	pw_loop_destroy_source(w->impl->loop, w->source);
	w->source = NULL;
	if (!w->dispatching)
		free(w);
}

static void timeout_callback(void *data, uint64_t expirations)
{
	(void) expirations;
	AvahiTimeout *t = data;
	t->callback(t, t->userdata);
}

static void timeout_update(AvahiTimeout *t, const struct timeval *tv)
{
	/* Avahi supplies an absolute wall-clock time. PipeWire timers use
	 * CLOCK_MONOTONIC, so arm a relative delay. Zero disarms timerfd. */
	struct timespec delay;
	if (tv) {
		AvahiUsec us = -avahi_age(tv);
		delay.tv_sec = us > 0 ? us / 1000000 : 0;
		delay.tv_nsec = us > 0 ? (us % 1000000) * 1000 : 1;
	}
	pw_loop_update_timer(t->impl->loop, t->source, tv ? &delay : NULL, NULL, false);
}

static AvahiTimeout *timeout_new(const AvahiPoll *api, const struct timeval *tv,
				 AvahiTimeoutCallback callback, void *userdata)
{
	struct impl *impl = api->userdata;
	AvahiTimeout *t = calloc(1, sizeof(*t));
	if (t == NULL)
		return NULL;
	t->impl = impl;
	t->callback = callback;
	t->userdata = userdata;
	t->source = pw_loop_add_timer(impl->loop, timeout_callback, t);
	if (t->source == NULL) {
		free(t);
		return NULL;
	}

	if (tv)
		timeout_update(t, tv);
	return t;
}

static void timeout_free(AvahiTimeout *t)
{
	pw_loop_destroy_source(t->impl->loop, t->source);
	free(t);
}

static const AvahiPoll avahi_poll_api = {
	.watch_new = watch_new,
	.watch_update = watch_update,
	.watch_get_events = watch_get_events,
	.watch_free = watch_free,
	.timeout_new = timeout_new,
	.timeout_update = timeout_update,
	.timeout_free = timeout_free,
};

AvahiPoll *pw_avahi_poll_new(struct pw_loop *loop)
{
	struct impl *impl = calloc(1, sizeof(*impl));
	if (impl == NULL)
		return NULL;
	impl->loop = loop;
	impl->api = avahi_poll_api;
	impl->api.userdata = impl;
	return &impl->api;
}

void pw_avahi_poll_free(AvahiPoll *p)
{
	struct impl *impl = SPA_CONTAINER_OF(p, struct impl, api);
	free(impl);
}

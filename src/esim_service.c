/* @@@LICENSE
*
* Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*
* LICENSE@@@ */

/*
 * com.webos.service.esim
 *
 * Two halves:
 *
 *   - Profile management (list, download, enable, delete) is SGP.22, which is
 *     lpac's job. See lpac_client.c.
 *   - Everything about the *card* - is there an eUICC, which slot is it in,
 *     which slot is live - is ofono's, over org.ofono.SimManager and the
 *     org.ofono.EuiccManager interface added for this work.
 *
 * The slot part matters more than it looks. On a phone whose eUICC sits in a
 * second physical slot behind a single logical modem (Pixel 3a, for one),
 * nothing on the eUICC is reachable until that slot is the active one, and a
 * profile stays unusable after enabling until the card is re-read.
 */

#include <string.h>
#include <stdlib.h>

#include <glib.h>
#include <gio/gio.h>
#include <luna-service2/lunaservice.h>
#include <pbnjson.h>

#include "esim_service.h"
#include "lpac_client.h"
#include "qr_scan.h"
#include "luna_service_utils.h"

#define ESIM_SERVICE_NAME		"com.webos.service.esim"

#define OFONO_SERVICE			"org.ofono"
#define OFONO_MANAGER_INTERFACE		"org.ofono.Manager"
#define OFONO_SIM_MANAGER_INTERFACE	"org.ofono.SimManager"
#define OFONO_EUICC_MANAGER_INTERFACE	"org.ofono.EuiccManager"
/*
 * The nemo slot-management extension. Needed because ofono only publishes
 * CardSlotCount on SimManager once a card is actually present - see
 * esim_slot_count_fallback().
 */
#define OFONO_MODEM_MANAGER_INTERFACE	"org.nemomobile.ofono.ModemManager"

/*
 * How long SIM property changes are gathered before getStatus subscribers
 * hear of them: a card coming up changes half a dozen properties at once.
 */
#define ESIM_STATUS_SETTLE_MS		300

/*
 * A read that lpac failed is not run again for a while; callers get the
 * failure meanwhile. First 10 s, doubling up to 5 min while it keeps
 * failing; a status change or a profile action that worked starts over.
 */
#ifndef ESIM_READ_BACKOFF_FIRST_S	/* the tests' is 1 */
#define ESIM_READ_BACKOFF_FIRST_S	10
#endif
#define ESIM_READ_BACKOFF_MAX_S		300

/* The reads callers make whenever they look at the card */
enum esim_read {
	ESIM_READ_CHIP_INFO,
	ESIM_READ_PROFILES,
	ESIM_READ_N
};

struct esim_read_state {
	struct esim_request *running;	/* its lpac run, if one is on */
	GPtrArray *waiters;		/* LSMessage *s answered with it */
	gint64 retry_at;		/* monotonic; lpac again from then */
	guint backoff_s;
	char *failure;			/* the reply until then */
};

extern GMainLoop *event_loop;

struct esim_service {
	LSHandle *handle;
	GDBusConnection *bus;
	char *modem;			/* modem exposing EuiccManager */
	guint prop_watch;
	guint status_settle;		/* timeout gathering property changes */
	char *last_status;		/* what getStatus subscribers last got */
	struct esim_read_state reads[ESIM_READ_N];
};

struct esim_request {
	struct esim_service *service;
	LSHandle *handle;
	LSMessage *message;

	/* For requests answered by lpac */
	char **argv;			/* lpac's arguments */
	lpac_result_cb done;		/* answers once lpac has finished */
	bool progress;			/* passes lpac's steps on */
	bool retried;			/* lpac has had its second run */
	int which_read;			/* enum esim_read, or -1 */
};

static struct esim_request *esim_request_new(struct esim_service *service,
					LSHandle *handle, LSMessage *message)
{
	struct esim_request *req = g_new0(struct esim_request, 1);

	req->service = service;
	req->handle = handle;
	req->message = message;
	req->which_read = -1;
	LSMessageRef(message);

	return req;
}

static void esim_request_free(struct esim_request *req)
{
	LSMessageUnref(req->message);
	g_strfreev(req->argv);
	g_free(req);
}

/*
 * Locating the modem. The interface only shows up on modems whose SIM driver
 * can do logical channels, so its presence is also the answer to "can this
 * device do eSIM at all".
 *
 * A device with one modem per logical slot lists EuiccManager on each, and
 * ofono doesn't list them in a fixed order. On a Pixel 6a, which uses one
 * logical slot at a time, /ril_1 came first after an ofono restart: no card,
 * ActiveCardSlot 1, while the eSIM was live on /ril_0 in slot 2, so the
 * Settings page showed the wrong slot as active (20 Dec 2026). With more
 * than one, take the one whose card opens the ISD-R: only the eUICC does,
 * a plain SIM refuses it. That is also how the eUICC is told from the SIM
 * with both in use (DSDS).
 *
 * An eUICC with no profile enabled shows as no card. On a Pixel 9a with a
 * SIM in the tray on /ril_0 and nothing on the eUICC yet, on /ril_1, the
 * modem with the card was the wrong one, and no first profile could be
 * downloaded: "lpac profile download failed (-1): euicc_init" (29 Dec
 * 2026). So when no card opens the ISD-R, the modems without a card are
 * asked too. If none does, it is the first with a card, or with no card
 * anywhere the lowest path, so the answer doesn't change with ofono's
 * order.
 */
static const guint8 esim_isdr_aid[] = {
	0xA0, 0x00, 0x00, 0x05, 0x59, 0x10, 0x10, 0xFF,
	0xFF, 0xFF, 0xFF, 0x89, 0x00, 0x00, 0x01, 0x00
};

static gboolean esim_modem_has_card(GDBusConnection *bus, const char *path)
{
	GVariant *reply, *dict;
	gboolean present = FALSE;

	reply = g_dbus_connection_call_sync(bus, OFONO_SERVICE, path,
			OFONO_SIM_MANAGER_INTERFACE, "GetProperties", NULL,
			G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE,
			10000, NULL, NULL);
	if (!reply)
		return FALSE;

	dict = g_variant_get_child_value(reply, 0);
	if (!g_variant_lookup(dict, "Present", "b", &present))
		present = FALSE;
	g_variant_unref(dict);
	g_variant_unref(reply);

	return present;
}

static gboolean esim_modem_has_isdr(GDBusConnection *bus, const char *path)
{
	GVariant *reply;
	gint32 session = 0;

	reply = g_dbus_connection_call_sync(bus, OFONO_SERVICE, path,
			OFONO_EUICC_MANAGER_INTERFACE, "OpenChannel",
			g_variant_new("(@ay)", g_variant_new_fixed_array(
				G_VARIANT_TYPE_BYTE, esim_isdr_aid,
				sizeof(esim_isdr_aid), 1)),
			G_VARIANT_TYPE("(i)"), G_DBUS_CALL_FLAGS_NONE,
			10000, NULL, NULL);
	if (!reply)
		return FALSE;

	g_variant_get(reply, "(i)", &session);
	g_variant_unref(reply);

	reply = g_dbus_connection_call_sync(bus, OFONO_SERVICE, path,
			OFONO_EUICC_MANAGER_INTERFACE, "CloseChannel",
			g_variant_new("(i)", session), NULL,
			G_DBUS_CALL_FLAGS_NONE, 10000, NULL, NULL);
	if (reply)
		g_variant_unref(reply);

	return TRUE;
}

static gboolean esim_modem_has_euicc(GVariant *props)
{
	GVariant *ifaces = g_variant_lookup_value(props, "Interfaces",
					G_VARIANT_TYPE_STRING_ARRAY);
	gboolean found = FALSE;

	if (ifaces) {
		GVariantIter names;
		const char *name;

		g_variant_iter_init(&names, ifaces);
		while (!found && g_variant_iter_next(&names, "&s", &name))
			found = !strcmp(name, OFONO_EUICC_MANAGER_INTERFACE);
		g_variant_unref(ifaces);
	}

	return found;
}

static char *esim_find_modem(GDBusConnection *bus)
{
	GVariant *reply, *modems, *props;
	GVariantIter iter;
	GPtrArray *candidates;
	const char *path;
	char *lowest = NULL;
	char *found = NULL;

	reply = g_dbus_connection_call_sync(bus, OFONO_SERVICE, "/",
			OFONO_MANAGER_INTERFACE, "GetModems", NULL,
			G_VARIANT_TYPE("(a(oa{sv}))"), G_DBUS_CALL_FLAGS_NONE,
			10000, NULL, NULL);
	if (!reply)
		return NULL;

	candidates = g_ptr_array_new_with_free_func(g_free);
	modems = g_variant_get_child_value(reply, 0);
	g_variant_iter_init(&iter, modems);

	while (g_variant_iter_next(&iter, "(&o@a{sv})", &path, &props)) {
		if (esim_modem_has_euicc(props)) {
			g_ptr_array_add(candidates, g_strdup(path));
			if (!lowest || strcmp(path, lowest) < 0) {
				g_free(lowest);
				lowest = g_strdup(path);
			}
		}
		g_variant_unref(props);
	}

	g_variant_unref(modems);
	g_variant_unref(reply);

	if (candidates->len > 1) {
		/* Borrowed from candidates */
		GPtrArray *cards = g_ptr_array_new();
		GPtrArray *empty = g_ptr_array_new();
		guint i;

		for (i = 0; i < candidates->len; i++) {
			if (esim_modem_has_card(bus, candidates->pdata[i]))
				g_ptr_array_add(cards, candidates->pdata[i]);
			else
				g_ptr_array_add(empty, candidates->pdata[i]);
		}
		/* The eUICC's card */
		for (i = 0; !found && i < cards->len; i++) {
			if (esim_modem_has_isdr(bus, cards->pdata[i]))
				found = g_strdup(cards->pdata[i]);
		}
		/* An eUICC with no profile enabled */
		for (i = 0; !found && i < empty->len; i++) {
			if (esim_modem_has_isdr(bus, empty->pdata[i]))
				found = g_strdup(empty->pdata[i]);
		}
		if (!found && cards->len)
			found = g_strdup(cards->pdata[0]);
		g_ptr_array_unref(cards);
		g_ptr_array_unref(empty);
	}
	/* One modem, or none with a card */
	if (!found) {
		found = lowest;
		lowest = NULL;
	}

	g_free(lowest);
	g_ptr_array_unref(candidates);
	return found;
}

/*
 * How many card slots this modem has, when ofono will not say.
 *
 * SimManager publishes CardSlotCount and ActiveCardSlot only while a card is
 * present: with none, GetProperties returns "Present" and nothing else.
 * That is exactly the state a single-SIM device is in when the eUICC is *not*
 * the active slot - sargo boots with persist.vendor.mdm.multisim.cfg=ss on
 * slot_1, so the eUICC on slot 2 has no card and neither does slot 1 unless a
 * physical SIM is fitted.
 *
 * Passing that straight through left the Settings page unable to help: its
 * "SIM slot" group is gated on slotCount > 1, which defaults to 1 when the
 * property is missing, so the button that would activate the eUICC's slot was
 * hidden precisely because that slot was not active. Nothing in the UI could
 * break the deadlock, and getProfiles just kept failing with the modem's
 * INTERNAL_ERR because there was no card to open a logical channel on.
 *
 * The number of modems ofono offers is the same number on every device that
 * has this problem - one modem per slot - and unlike CardSlotCount it is
 * available with no card at all. Verified on sargo: GetAvailableModems returns
 * /ril_0 and /ril_1, and CardSlotCount reads 2 once a card is present.
 *
 * Returns 0 when the count cannot be determined, in which case the caller
 * reports nothing and the page behaves as it did before.
 */
static int esim_slot_count_fallback(GDBusConnection *bus)
{
	GVariant *reply;
	GVariant *paths;
	int count = 0;

	reply = g_dbus_connection_call_sync(bus, OFONO_SERVICE, "/",
			OFONO_MODEM_MANAGER_INTERFACE, "GetAvailableModems",
			NULL, G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE,
			10000, NULL, NULL);

	if (!reply)
		return 0;

	paths = g_variant_get_child_value(reply, 0);
	count = (int) g_variant_n_children(paths);
	g_variant_unref(paths);
	g_variant_unref(reply);

	return count;
}

static jvalue_ref esim_build_status(struct esim_service *service)
{
	jvalue_ref reply = jobject_create();
	GVariant *props = NULL;
	gboolean slot_count_from_props = FALSE;

	g_free(service->modem);
	service->modem = service->bus ? esim_find_modem(service->bus) : NULL;
	lpac_set_modem(service->modem);

	jobject_put(reply, J_CSTR_TO_JVAL("returnValue"), jboolean_create(true));
	jobject_put(reply, J_CSTR_TO_JVAL("available"),
			jboolean_create(service->modem != NULL));

	if (!service->modem)
		return reply;

	jobject_put(reply, J_CSTR_TO_JVAL("modemPath"),
			jstring_create(service->modem));

	props = g_dbus_connection_call_sync(service->bus, OFONO_SERVICE,
			service->modem, OFONO_SIM_MANAGER_INTERFACE,
			"GetProperties", NULL, G_VARIANT_TYPE("(a{sv})"),
			G_DBUS_CALL_FLAGS_NONE, 10000, NULL, NULL);

	if (props) {
		GVariant *dict = g_variant_get_child_value(props, 0);
		guint32 u32 = 0;
		gboolean present = FALSE;
		const char *iccid = NULL;
		GVariant *v;

		if (g_variant_lookup(dict, "CardSlotCount", "u", &u32)) {
			jobject_put(reply, J_CSTR_TO_JVAL("slotCount"),
					jnumber_create_i32(u32));
			slot_count_from_props = TRUE;
		}

		if (g_variant_lookup(dict, "ActiveCardSlot", "u", &u32))
			jobject_put(reply, J_CSTR_TO_JVAL("activeSlot"),
					jnumber_create_i32(u32));

		if (g_variant_lookup(dict, "Present", "b", &present))
			jobject_put(reply, J_CSTR_TO_JVAL("simPresent"),
					jboolean_create(present));

		v = g_variant_lookup_value(dict, "CardIdentifier",
						G_VARIANT_TYPE_STRING);
		if (v) {
			iccid = g_variant_get_string(v, NULL);
			jobject_put(reply, J_CSTR_TO_JVAL("iccid"),
					jstring_create(iccid));
			g_variant_unref(v);
		}

		g_variant_unref(dict);
		g_variant_unref(props);
	}

	/*
	 * No card, so no CardSlotCount. Say how many slots there are anyway -
	 * without it the Settings page cannot offer the switch that would make
	 * the eUICC reachable. activeSlot is deliberately left absent: it is
	 * genuinely unknown here, and the page treats "unknown" as "offer every
	 * slot" rather than guessing one and disabling its button.
	 */
	if (!slot_count_from_props && service->bus) {
		int slots = esim_slot_count_fallback(service->bus);

		if (slots > 1)
			jobject_put(reply, J_CSTR_TO_JVAL("slotCount"),
					jnumber_create_i32(slots));
	}

	return reply;
}

static bool esim_get_status(LSHandle *handle, LSMessage *message, void *user_data)
{
	struct esim_service *service = user_data;
	jvalue_ref reply;
	bool subscribed;

	subscribed = luna_service_check_for_subscription_and_process(handle,
								message);

	reply = esim_build_status(service);
	jobject_put(reply, J_CSTR_TO_JVAL("subscribed"),
			jboolean_create(subscribed));

	luna_service_message_validate_and_send(handle, message, reply);
	j_release(&reply);

	return true;
}

/* Something changed on the card: failed reads are worth trying again */
static void esim_reads_reset(struct esim_service *service)
{
	guint i;

	for (i = 0; i < ESIM_READ_N; i++) {
		service->reads[i].retry_at = 0;
		service->reads[i].backoff_s = 0;
		g_clear_pointer(&service->reads[i].failure, g_free);
	}
}

/*
 * Tells getStatus subscribers, when there is something new to tell.
 *
 * A status they already have is not sent again: a subscriber takes every
 * status as "the card may have changed" and reads the chip info and the
 * profile list again, two lpac runs with a logical channel each. ofono
 * changes SIM properties that the status doesn't carry, and on both modems,
 * so passing every change on made each of them cost two lpac runs.
 */
static void esim_post_status(struct esim_service *service)
{
	jvalue_ref reply = esim_build_status(service);
	const char *json = jvalue_stringify(reply);

	if (json && !g_strcmp0(json, service->last_status)) {
		j_release(&reply);
		return;
	}

	g_free(service->last_status);
	service->last_status = g_strdup(json);
	esim_reads_reset(service);
	luna_service_post_subscription(service->handle, "/", "getStatus", reply);
	j_release(&reply);
}

static gboolean esim_status_settled(gpointer user_data)
{
	struct esim_service *service = user_data;

	service->status_settle = 0;
	esim_post_status(service);

	return G_SOURCE_REMOVE;
}

static void esim_sim_props_changed(GDBusConnection *bus, const char *sender,
			const char *path, const char *interface,
			const char *signal, GVariant *params, gpointer user_data)
{
	struct esim_service *service = user_data;

	/*
	 * Slot switches and profile enables both surface here, and both are
	 * things the UI has to notice - see the card-reset note at the top.
	 * They come in bursts; one status goes out once a burst is over.
	 */
	if (!service->status_settle)
		service->status_settle = g_timeout_add(ESIM_STATUS_SETTLE_MS,
						esim_status_settled, service);
}

/* --- lpac-backed methods ------------------------------------------------- */

static jvalue_ref esim_lpac_build_reply(int code, const char *message,
							jvalue_ref result)
{
	jvalue_ref reply = jobject_create();

	if (code == 0) {
		jobject_put(reply, J_CSTR_TO_JVAL("returnValue"),
				jboolean_create(true));
		if (jis_valid(result))
			jobject_put(reply, J_CSTR_TO_JVAL("result"),
					jvalue_duplicate(result));
	} else {
		jobject_put(reply, J_CSTR_TO_JVAL("returnValue"),
				jboolean_create(false));
		jobject_put(reply, J_CSTR_TO_JVAL("errorCode"),
				jnumber_create_i32(code));
		jobject_put(reply, J_CSTR_TO_JVAL("errorText"),
				jstring_create(message ? message : "lpac failed"));
		/*
		 * lpac names the step that failed; the server's own word for
		 * why - "Invalid", "NoEligibleProfile" - arrives beside it as
		 * data. Without that the caller knows where it stopped but not
		 * what to tell the user about it.
		 */
		if (jis_valid(result))
			jobject_put(reply, J_CSTR_TO_JVAL("errorDetail"),
					jvalue_duplicate(result));
	}

	return reply;
}

static void esim_lpac_reply(int code, const char *message, jvalue_ref result,
							void *user_data)
{
	struct esim_request *req = user_data;
	jvalue_ref reply = esim_lpac_build_reply(code, message, result);

	/* A profile action went through: the card is not what it was */
	if (code == 0)
		esim_reads_reset(req->service);

	luna_service_message_validate_and_send(req->handle, req->message, reply);
	j_release(&reply);
	esim_request_free(req);
}

static void esim_lpac_progress(const char *step, void *user_data)
{
	struct esim_request *req = user_data;
	jvalue_ref update = jobject_create();

	/*
	 * A download is a dozen round trips to the SM-DP+ and takes long
	 * enough that a silent UI looks hung. Subscribers of the originating
	 * call get each step as it happens.
	 */
	jobject_put(update, J_CSTR_TO_JVAL("returnValue"), jboolean_create(true));
	jobject_put(update, J_CSTR_TO_JVAL("stage"), jstring_create(step));

	luna_service_post_subscription(req->handle, "/", "downloadProfile",
					update);
	j_release(&update);
}

/*
 * Puts an lpac failure in the journal. Before this it reached only the
 * caller, and the Settings page shows it on a status line that is gone
 * once the page is: a failed download left nothing behind to read the
 * SM-DP+'s reason from. Only lpac's command goes in - "profile download" -
 * never its arguments, which can be an activation code.
 */
static void esim_lpac_log_failure(char **argv, int code, const char *message,
						jvalue_ref result)
{
	const char *detail = NULL;
	raw_buffer buf = { 0 };

	if (jis_string(result)) {
		buf = jstring_get_fast(result);
	} else if (jis_valid(result) && !jis_null(result)) {
		detail = jvalue_stringify(result);
		buf = j_cstr_to_buffer(detail ? detail : "");
	}

	g_warning("lpac %s %s failed (%d): %s%s%.*s%s",
			argv[0], argv[1] ? argv[1] : "", code,
			message ? message : "no result",
			buf.m_len ? " (" : "", (int) buf.m_len,
			buf.m_str ? buf.m_str : "", buf.m_len ? ")" : "");
}

/*
 * A stale channel to the ISD-R.
 *
 * The eUICC lets one logical channel at a time select its ISD-R, and lpac
 * opens one per run. When a modem is slow on SIM requests, ofono can give
 * up on the open while the modem goes on and opens the channel anyway
 * (seen on the sargo, ofono-binder-plugin's 20 s timeout against about
 * 30 s per request). Nobody holds that channel, nobody closes it, and
 * every lpac after it fails to open its own: lpac says "euicc_init", for
 * good, until the card or ofono is reset.
 *
 * ofono doesn't know the channel and nor does lpac, so after an
 * euicc_init the adapter looks for it: it asks each of the first few
 * channels for the eUICC's data, which only the ISD-R answers, and closes
 * the channels that do. That leaves alone a channel some other applet is
 * held on - an ISIM, for IMS authentication - and a closed one. No lpac
 * runs meanwhile: the queue is held, as a queued lpac would open the same
 * kind of channel. Then lpac is run once more, except for a download,
 * which is the user's to start again.
 */
#define ESIM_STALE_CHANNELS		3	/* the basic channels, 1 to 3 */
#define ESIM_STALE_TIMEOUT_MS		30000	/* a slow modem's request */

struct esim_recovery {
	struct esim_request *req;
	int channel;
	guint closed;

	/* lpac's failure, the answer if no channel was closed */
	int code;
	char *message;
	jvalue_ref result;
};

static void esim_recovery_probe(struct esim_recovery *rec);
static void esim_lpac_finished(int code, const char *message,
				jvalue_ref result, void *user_data);

static void esim_recovery_done(struct esim_recovery *rec)
{
	struct esim_request *req = rec->req;
	bool download = req->argv[1] && !strcmp(req->argv[0], "profile") &&
			!strcmp(req->argv[1], "download");
	bool again = rec->closed && !download;

	if (again) {
		/* Queued while held, started on the lpac_resume() below */
		if (!lpac_run((const char * const *) req->argv,
				esim_lpac_finished,
				req->progress ? esim_lpac_progress : NULL, req))
			req->done(-1, "could not run lpac", jinvalid(), req);
	} else {
		req->done(rec->code, rec->message, rec->result, req);
	}

	lpac_resume();

	g_free(rec->message);
	j_release(&rec->result);
	g_free(rec);
}

static void esim_recovery_next(struct esim_recovery *rec)
{
	if (++rec->channel > ESIM_STALE_CHANNELS)
		esim_recovery_done(rec);
	else
		esim_recovery_probe(rec);
}

static void esim_recovery_closed(GObject *source, GAsyncResult *res,
						gpointer user_data)
{
	struct esim_recovery *rec = user_data;
	GError *error = NULL;
	GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source),
							res, &error);

	if (reply) {
		g_message("Closed stale channel %d to the eUICC's ISD-R",
				rec->channel);
		rec->closed++;
		g_variant_unref(reply);
	} else {
		g_warning("Could not close stale channel %d to the ISD-R: %s",
				rec->channel, error->message);
		g_error_free(error);
	}

	esim_recovery_next(rec);
}

/* The ISD-R's answer to GetEuiccData: the EID in BF3E, or more to come */
static bool esim_is_isdr_answer(GVariant *reply)
{
	GVariant *bytes = g_variant_get_child_value(reply, 0);
	gsize n = 0;
	const guint8 *b = g_variant_get_fixed_array(bytes, &n, 1);
	bool isdr = (n >= 4 && b[0] == 0xBF && b[1] == 0x3E &&
				b[n - 2] == 0x90 && b[n - 1] == 0x00) ||
			(n >= 2 && b[n - 2] == 0x61);

	g_variant_unref(bytes);

	return isdr;
}

static void esim_recovery_probed(GObject *source, GAsyncResult *res,
						gpointer user_data)
{
	struct esim_recovery *rec = user_data;
	struct esim_service *service = rec->req->service;
	GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source),
							res, NULL);
	bool isdr = reply && esim_is_isdr_answer(reply);

	if (reply)
		g_variant_unref(reply);

	if (!isdr || !service->modem) {
		/* Not open, or not the ISD-R's */
		esim_recovery_next(rec);
		return;
	}

	g_dbus_connection_call(service->bus, OFONO_SERVICE, service->modem,
			OFONO_EUICC_MANAGER_INTERFACE, "CloseChannel",
			g_variant_new("(i)", (gint32) rec->channel), NULL,
			G_DBUS_CALL_FLAGS_NONE, ESIM_STALE_TIMEOUT_MS, NULL,
			esim_recovery_closed, rec);
}

static void esim_recovery_probe(struct esim_recovery *rec)
{
	struct esim_service *service = rec->req->service;
	/* STORE DATA GetEuiccData(EID), case 4, on this channel */
	guint8 apdu[] = { 0x80, 0xE2, 0x91, 0x00, 0x06,
			0xBF, 0x3E, 0x03, 0x5C, 0x01, 0x5A, 0x00 };

	apdu[0] |= (guint8) rec->channel;

	g_dbus_connection_call(service->bus, OFONO_SERVICE, service->modem,
			OFONO_EUICC_MANAGER_INTERFACE, "TransmitApdu",
			g_variant_new("(i@ay)", (gint32) rec->channel,
				g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE,
					apdu, sizeof(apdu), 1)),
			G_VARIANT_TYPE("(ay)"), G_DBUS_CALL_FLAGS_NONE,
			ESIM_STALE_TIMEOUT_MS, NULL, esim_recovery_probed, rec);
}

/* True when this failure is a stale channel's and the hunt is on */
static bool esim_recover(struct esim_request *req, int code,
				const char *message, jvalue_ref result)
{
	struct esim_recovery *rec;

	if (code == 0 || g_strcmp0(message, "euicc_init") != 0 ||
			req->retried || !req->service->bus ||
			!req->service->modem)
		return false;

	req->retried = true;

	rec = g_new0(struct esim_recovery, 1);
	rec->req = req;
	rec->channel = 1;
	rec->code = code;
	rec->message = g_strdup(message);
	rec->result = jis_valid(result) ? jvalue_duplicate(result) : jinvalid();

	/* Taken here, in lpac's callback, before the next lpac can start */
	lpac_pause();
	esim_recovery_probe(rec);

	return true;
}

static void esim_lpac_finished(int code, const char *message,
				jvalue_ref result, void *user_data)
{
	struct esim_request *req = user_data;

	if (code != 0)
		esim_lpac_log_failure(req->argv, code, message, result);

	if (esim_recover(req, code, message, result))
		return;

	req->done(code, message, result, req);
}

/*
 * Runs lpac for req; done answers it. On false, lpac could not be started
 * and nothing has been answered.
 */
static bool esim_lpac_start(struct esim_request *req,
				const char * const *argv, lpac_result_cb done,
				bool with_progress)
{
	req->argv = g_strdupv((char **) argv);
	req->done = done;
	req->progress = with_progress;

	return lpac_run(argv, esim_lpac_finished,
			with_progress ? esim_lpac_progress : NULL, req);
}

static bool esim_run_lpac(struct esim_service *service, LSHandle *handle,
			LSMessage *message, const char * const *argv,
			bool with_progress)
{
	struct esim_request *req = esim_request_new(service, handle, message);

	if (!esim_lpac_start(req, argv, esim_lpac_reply, with_progress)) {
		luna_service_message_reply_custom_error(handle, message,
				"Could not run lpac");
		esim_request_free(req);
	}

	return true;
}

/*
 * getChipInfo and getProfiles.
 *
 * Callers read these whenever they look at the card - the Settings page
 * reads both on every status it gets - and each is an lpac run with a
 * logical channel of its own. So a read that comes while the same read is
 * on joins it and gets its answer. And a read that failed is answered with
 * that failure for a while instead of being run again: a card that can't
 * be read now isn't readable a second later, and on a modem slow on SIM
 * requests every run that fails takes the card away from the next caller.
 */
static void esim_read_done(int code, const char *message, jvalue_ref result,
							void *user_data)
{
	struct esim_request *req = user_data;
	struct esim_read_state *st = &req->service->reads[req->which_read];
	jvalue_ref reply = esim_lpac_build_reply(code, message, result);
	guint i;

	if (code != 0) {
		st->backoff_s = st->backoff_s ?
				MIN(st->backoff_s * 2, ESIM_READ_BACKOFF_MAX_S) :
				ESIM_READ_BACKOFF_FIRST_S;
		st->retry_at = g_get_monotonic_time() +
				st->backoff_s * G_TIME_SPAN_SECOND;
		g_free(st->failure);
		st->failure = g_strdup(jvalue_stringify(reply));
	} else {
		st->retry_at = 0;
		st->backoff_s = 0;
		g_clear_pointer(&st->failure, g_free);
	}

	luna_service_message_validate_and_send(req->handle, req->message, reply);
	for (i = 0; i < st->waiters->len; i++)
		luna_service_message_validate_and_send(req->handle,
				g_ptr_array_index(st->waiters, i), reply);
	g_ptr_array_set_size(st->waiters, 0);
	st->running = NULL;

	j_release(&reply);
	esim_request_free(req);
}

static bool esim_read(struct esim_service *service, LSHandle *handle,
			LSMessage *message, enum esim_read which,
			const char * const *argv)
{
	struct esim_read_state *st = &service->reads[which];
	gint64 now = g_get_monotonic_time();
	struct esim_request *req;

	if (st->failure && now < st->retry_at) {
		jvalue_ref reply = jdom_create(j_cstr_to_buffer(st->failure),
						jschema_all(), NULL);

		if (jis_object(reply)) {
			jobject_put(reply, J_CSTR_TO_JVAL("retryAfter"),
				jnumber_create_i32((int32_t) ((st->retry_at - now +
					G_TIME_SPAN_SECOND - 1) /
					G_TIME_SPAN_SECOND)));
			luna_service_message_validate_and_send(handle, message,
								reply);
			j_release(&reply);
			return true;
		}
		j_release(&reply);
	}

	if (st->running) {
		LSMessageRef(message);
		g_ptr_array_add(st->waiters, message);
		return true;
	}

	req = esim_request_new(service, handle, message);
	req->which_read = which;
	if (!esim_lpac_start(req, argv, esim_read_done, false)) {
		luna_service_message_reply_custom_error(handle, message,
				"Could not run lpac");
		esim_request_free(req);
		return true;
	}
	st->running = req;

	return true;
}

static bool esim_get_chip_info(LSHandle *handle, LSMessage *message,
							void *user_data)
{
	const char * const argv[] = { "chip", "info", NULL };

	return esim_read(user_data, handle, message, ESIM_READ_CHIP_INFO, argv);
}

static bool esim_get_profiles(LSHandle *handle, LSMessage *message,
							void *user_data)
{
	const char * const argv[] = { "profile", "list", NULL };

	return esim_read(user_data, handle, message, ESIM_READ_PROFILES, argv);
}

/* Pulls a required string out of the request, or replies with an error. */
static char *esim_get_string_param(LSHandle *handle, LSMessage *message,
				jvalue_ref parsed, const char *name)
{
	raw_buffer buf;
	jvalue_ref value = jobject_get(parsed, j_cstr_to_buffer(name));

	if (!jis_string(value)) {
		luna_service_message_reply_error_invalid_params(handle, message);
		return NULL;
	}

	buf = jstring_get_fast(value);

	return g_strndup(buf.m_str, buf.m_len);
}

static bool esim_download_profile(LSHandle *handle, LSMessage *message,
							void *user_data)
{
	jvalue_ref parsed = luna_service_message_parse_and_validate(
					LSMessageGetPayload(message));
	char *smdp = NULL;
	char *code = NULL;
	char *confirm = NULL;
	jvalue_ref value;
	bool ret = true;

	if (!jis_valid(parsed)) {
		luna_service_message_reply_error_bad_json(handle, message);
		return true;
	}

	smdp = esim_get_string_param(handle, message, parsed, "smdp");
	if (!smdp)
		goto done;

	code = esim_get_string_param(handle, message, parsed, "activationCode");
	if (!code)
		goto done;

	value = jobject_get(parsed, J_CSTR_TO_BUF("confirmationCode"));
	if (jis_string(value)) {
		raw_buffer buf = jstring_get_fast(value);

		confirm = g_strndup(buf.m_str, buf.m_len);
	}

	if (confirm) {
		const char * const argv[] = { "profile", "download",
				"-s", smdp, "-m", code, "-c", confirm, NULL };

		ret = esim_run_lpac(user_data, handle, message, argv, true);
	} else {
		const char * const argv[] = { "profile", "download",
				"-s", smdp, "-m", code, NULL };

		ret = esim_run_lpac(user_data, handle, message, argv, true);
	}

done:
	g_free(smdp);
	g_free(code);
	g_free(confirm);
	j_release(&parsed);

	return ret;
}

/*
 * Enabling or disabling a profile.
 *
 * lpac switches the profile on the eUICC, but the eUICC applies the switch
 * only when the card is reset, and the modem keeps reporting the old card
 * until then: no SIM after an enable, the old one after a disable. lpac can
 * ask the eUICC for a REFRESH instead (its refresh flag), but that is a
 * proactive command, and a modem with no STK session on the card - which is
 * what a blank eUICC has - never fetches it. Seen on the Brax3: the eUICC
 * answered the enable with 91 0B and nothing came of it.
 *
 * So once lpac is done, ofono is asked to power the card down and up. The
 * reply waits for that and says whether it happened: the profile change
 * itself has succeeded either way, but without the reset it takes effect
 * only after a reboot.
 */
struct esim_switch {
	struct esim_request *req;
	jvalue_ref result;		/* lpac's, passed on */
};

static void esim_switch_reply(struct esim_switch *sw, gboolean reset,
				const char *reset_error)
{
	struct esim_request *req = sw->req;
	jvalue_ref reply = jobject_create();

	jobject_put(reply, J_CSTR_TO_JVAL("returnValue"), jboolean_create(true));
	if (jis_valid(sw->result))
		jobject_put(reply, J_CSTR_TO_JVAL("result"),
				jvalue_duplicate(sw->result));
	jobject_put(reply, J_CSTR_TO_JVAL("cardReset"), jboolean_create(reset));
	if (reset_error)
		jobject_put(reply, J_CSTR_TO_JVAL("cardResetError"),
				jstring_create(reset_error));

	luna_service_message_validate_and_send(req->handle, req->message, reply);
	j_release(&reply);

	/* The card is coming back with the other profile */
	esim_post_status(req->service);

	j_release(&sw->result);
	esim_request_free(req);
	g_free(sw);
}

static void esim_reset_card_cb(GObject *source, GAsyncResult *res,
							gpointer user_data)
{
	struct esim_switch *sw = user_data;
	GError *error = NULL;
	GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source),
							res, &error);

	if (reply) {
		g_variant_unref(reply);
		esim_reads_reset(sw->req->service);
		esim_switch_reply(sw, TRUE, NULL);
	} else {
		g_warning("Could not reset the card after the profile switch: %s",
				error->message);
		esim_switch_reply(sw, FALSE, error->message);
		g_error_free(error);
	}
}

static void esim_switch_lpac_reply(int code, const char *message,
				jvalue_ref result, void *user_data)
{
	struct esim_request *req = user_data;
	struct esim_service *service = req->service;
	struct esim_switch *sw;

	if (code != 0) {
		/* Nothing changed on the card, nothing to reset */
		esim_lpac_reply(code, message, result, req);
		return;
	}

	sw = g_new0(struct esim_switch, 1);
	sw->req = req;
	sw->result = jis_valid(result) ? jvalue_duplicate(result) : jinvalid();

	if (!service->modem) {
		esim_switch_reply(sw, FALSE, "No modem with eUICC support");
		return;
	}

	/*
	 * lpac has exited by now, so its logical channel is closed. Powering
	 * the card down takes a moment and coming back up longer; 30 s is
	 * well past what the Brax3 needs.
	 */
	g_dbus_connection_call(service->bus, OFONO_SERVICE, service->modem,
			OFONO_EUICC_MANAGER_INTERFACE, "ResetCard", NULL, NULL,
			G_DBUS_CALL_FLAGS_NONE, 30000, NULL,
			esim_reset_card_cb, sw);
}

/* enable / disable / delete all take just an iccid */
static bool esim_profile_action(LSHandle *handle, LSMessage *message,
				void *user_data, const char *action)
{
	jvalue_ref parsed = luna_service_message_parse_and_validate(
					LSMessageGetPayload(message));
	char *iccid;
	bool ret;

	if (!jis_valid(parsed)) {
		luna_service_message_reply_error_bad_json(handle, message);
		return true;
	}

	iccid = esim_get_string_param(handle, message, parsed, "iccid");
	if (!iccid) {
		j_release(&parsed);
		return true;
	}

	{
		const char * const argv[] = { "profile", action, iccid, NULL };

		if (strcmp(action, "enable") != 0 &&
				strcmp(action, "disable") != 0) {
			ret = esim_run_lpac(user_data, handle, message, argv,
						false);
		} else {
			struct esim_request *req = esim_request_new(user_data,
							handle, message);

			if (!esim_lpac_start(req, argv, esim_switch_lpac_reply,
						false)) {
				luna_service_message_reply_custom_error(handle,
						message, "Could not run lpac");
				esim_request_free(req);
			}
			ret = true;
		}
	}

	g_free(iccid);
	j_release(&parsed);

	return ret;
}

static bool esim_enable_profile(LSHandle *handle, LSMessage *message, void *d)
{
	return esim_profile_action(handle, message, d, "enable");
}

static bool esim_disable_profile(LSHandle *handle, LSMessage *message, void *d)
{
	return esim_profile_action(handle, message, d, "disable");
}

static bool esim_delete_profile(LSHandle *handle, LSMessage *message, void *d)
{
	return esim_profile_action(handle, message, d, "delete");
}

static bool esim_set_profile_nickname(LSHandle *handle, LSMessage *message,
							void *user_data)
{
	jvalue_ref parsed = luna_service_message_parse_and_validate(
					LSMessageGetPayload(message));
	char *iccid = NULL;
	char *nickname = NULL;
	bool ret = true;

	if (!jis_valid(parsed)) {
		luna_service_message_reply_error_bad_json(handle, message);
		return true;
	}

	iccid = esim_get_string_param(handle, message, parsed, "iccid");
	if (!iccid)
		goto done;

	nickname = esim_get_string_param(handle, message, parsed, "nickname");
	if (!nickname)
		goto done;

	{
		const char * const argv[] = { "profile", "nickname",
						iccid, nickname, NULL };

		ret = esim_run_lpac(user_data, handle, message, argv, false);
	}

done:
	g_free(iccid);
	g_free(nickname);
	j_release(&parsed);

	return ret;
}

/* --- slot switching ------------------------------------------------------ */

static bool esim_set_active_slot(LSHandle *handle, LSMessage *message,
							void *user_data)
{
	struct esim_service *service = user_data;
	jvalue_ref parsed = luna_service_message_parse_and_validate(
					LSMessageGetPayload(message));
	GError *error = NULL;
	GVariant *reply;
	int32_t slot = 0;

	if (!jis_valid(parsed)) {
		luna_service_message_reply_error_bad_json(handle, message);
		return true;
	}

	if (jnumber_get_i32(jobject_get(parsed, J_CSTR_TO_BUF("slot")),
				&slot) != CONV_OK || slot < 1) {
		luna_service_message_reply_error_invalid_params(handle, message);
		j_release(&parsed);
		return true;
	}

	j_release(&parsed);

	if (!service->modem) {
		luna_service_message_reply_custom_error(handle, message,
				"No modem with eUICC support");
		return true;
	}

	/*
	 * ofono numbers card slots from 1. This is a synchronous call because
	 * ofono only answers once the modem has acted on it, and the reply is
	 * what tells us whether the switch took.
	 */
	reply = g_dbus_connection_call_sync(service->bus, OFONO_SERVICE,
			service->modem, OFONO_SIM_MANAGER_INTERFACE,
			"SetProperty",
			g_variant_new("(sv)", "ActiveCardSlot",
					g_variant_new_uint32(slot)),
			NULL, G_DBUS_CALL_FLAGS_NONE, 60000, NULL, &error);

	if (!reply) {
		/*
		 * Switching back too soon after a previous switch fails: the
		 * card is still being re-read. Worth surfacing verbatim so the
		 * UI can suggest a retry rather than claiming the hardware is
		 * broken.
		 */
		luna_service_message_reply_custom_error(handle, message,
				error ? error->message : "SetProperty failed");
		if (error)
			g_error_free(error);
		return true;
	}

	g_variant_unref(reply);
	luna_service_message_reply_success(handle, message);
	esim_reads_reset(service);
	esim_post_status(service);

	return true;
}

/* --- reading an activation code off a QR ---------------------------------- */

static void esim_qr_scan_cb(const char *text, const char *error,
							void *user_data)
{
	struct esim_request *req = user_data;
	jvalue_ref reply = jobject_create();

	if (!text) {
		jobject_put(reply, J_CSTR_TO_JVAL("returnValue"),
				jboolean_create(false));
		jobject_put(reply, J_CSTR_TO_JVAL("errorText"),
				jstring_create(error ? error : "no barcode found"));
		goto send;
	}

	jobject_put(reply, J_CSTR_TO_JVAL("returnValue"), jboolean_create(true));
	jobject_put(reply, J_CSTR_TO_JVAL("text"), jstring_create(text));

	/*
	 * An eSIM QR holds an SGP.22 activation code:
	 *   "LPA:1$<smdp>$<matching id>[$<smdp oid>[$<cc required flag>]]"
	 * The confirmation code itself is never in the QR - the operator hands
	 * it out separately; the last field only says ("1") that one is needed.
	 * Split it here so the caller does not have to know the format - and
	 * so a QR that is not an activation code is reported as such rather
	 * than silently filling the fields with nonsense.
	 */
	if (!strncmp(text, "LPA:", 4)) {
		char **parts = g_strsplit(text + 4, "$", -1);
		guint n = g_strv_length(parts);

		if (n >= 3 && !strcmp(parts[0], "1")) {
			jobject_put(reply, J_CSTR_TO_JVAL("smdp"),
					jstring_create(parts[1]));
			jobject_put(reply, J_CSTR_TO_JVAL("activationCode"),
					jstring_create(parts[2]));
			jobject_put(reply,
				J_CSTR_TO_JVAL("confirmationCodeRequired"),
				jboolean_create(n >= 5 &&
						!strcmp(parts[4], "1")));
		}

		g_strfreev(parts);
	}

send:
	luna_service_message_validate_and_send(req->handle, req->message, reply);
	j_release(&reply);
	esim_request_free(req);
}

static bool esim_scan_qr_code(LSHandle *handle, LSMessage *message,
							void *user_data)
{
	struct esim_service *service = user_data;
	jvalue_ref parsed = luna_service_message_parse_and_validate(
					LSMessageGetPayload(message));
	struct esim_request *req;
	char *path;

	if (!jis_valid(parsed)) {
		luna_service_message_reply_error_bad_json(handle, message);
		return true;
	}

	path = esim_get_string_param(handle, message, parsed, "path");
	j_release(&parsed);

	if (!path)
		return true;

	req = esim_request_new(service, handle, message);

	if (!qr_scan_file(path, esim_qr_scan_cb, req)) {
		luna_service_message_reply_custom_error(handle, message,
				"Could not start the QR decoder. Is the zbar "
				"GStreamer element installed?");
		esim_request_free(req);
	}

	g_free(path);

	return true;
}

static LSMethod esim_service_methods[] = {
	{ "getStatus", esim_get_status },
	{ "getChipInfo", esim_get_chip_info },
	{ "getProfiles", esim_get_profiles },
	{ "downloadProfile", esim_download_profile },
	{ "enableProfile", esim_enable_profile },
	{ "disableProfile", esim_disable_profile },
	{ "deleteProfile", esim_delete_profile },
	{ "setProfileNickname", esim_set_profile_nickname },
	{ "setActiveSlot", esim_set_active_slot },
	{ "scanQrCode", esim_scan_qr_code },
	{ NULL, NULL },
};

struct esim_service *esim_service_create(void)
{
	struct esim_service *service;
	LSError error;

	service = g_new0(struct esim_service, 1);
	{
		guint i;

		for (i = 0; i < ESIM_READ_N; i++)
			service->reads[i].waiters = g_ptr_array_new_with_free_func(
					(GDestroyNotify) LSMessageUnref);
	}

	LSErrorInit(&error);

	if (!LSRegister(ESIM_SERVICE_NAME, &service->handle, &error)) {
		g_critical("Failed to register %s: %s", ESIM_SERVICE_NAME,
				error.message);
		goto error;
	}

	if (!LSGmainAttach(service->handle, event_loop, &error)) {
		g_critical("Failed to attach %s to the main loop: %s",
				ESIM_SERVICE_NAME, error.message);
		goto error;
	}

	if (!LSRegisterCategory(service->handle, "/", esim_service_methods,
				NULL, NULL, &error)) {
		g_critical("Failed to register the service category: %s",
				error.message);
		goto error;
	}

	if (!LSCategorySetData(service->handle, "/", service, &error)) {
		g_critical("Could not set service data: %s", error.message);
		goto error;
	}

	service->bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
	if (!service->bus) {
		g_warning("Could not connect to the system bus");
	} else {
		service->modem = esim_find_modem(service->bus);
		lpac_set_modem(service->modem);

		service->prop_watch = g_dbus_connection_signal_subscribe(
				service->bus, OFONO_SERVICE,
				OFONO_SIM_MANAGER_INTERFACE, "PropertyChanged",
				NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
				esim_sim_props_changed, service, NULL);
	}

	return service;

error:
	LSErrorFree(&error);
	{
		guint i;

		for (i = 0; i < ESIM_READ_N; i++)
			g_ptr_array_unref(service->reads[i].waiters);
	}
	g_free(service);

	return NULL;
}

void esim_service_free(struct esim_service *service)
{
	LSError error;

	if (!service)
		return;

	LSErrorInit(&error);

	if (service->status_settle)
		g_source_remove(service->status_settle);

	if (service->bus) {
		if (service->prop_watch)
			g_dbus_connection_signal_unsubscribe(service->bus,
							service->prop_watch);
		g_object_unref(service->bus);
	}

	if (service->handle && !LSUnregister(service->handle, &error)) {
		g_warning("Could not unregister service: %s", error.message);
		LSErrorFree(&error);
	}

	{
		guint i;

		for (i = 0; i < ESIM_READ_N; i++) {
			g_ptr_array_unref(service->reads[i].waiters);
			g_free(service->reads[i].failure);
		}
	}

	lpac_set_modem(NULL);
	g_free(service->modem);
	g_free(service->last_status);
	g_free(service);
}

// vim:ts=4:sw=4:noexpandtab

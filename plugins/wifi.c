/* SPDX-License-Identifier: MIT */
/* The shell can read the current station without network control privileges. */
#include <linux/nl80211.h>
#include <net/if.h>
#include <netlink/genl/ctrl.h>
#include <netlink/genl/genl.h>
#include <netlink/msg.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "starry-plugin.h"

static int station_info(struct nl_msg *msg, void *data) {
	struct nlattr *attrs[NL80211_ATTR_MAX + 1];
	struct nlattr *info[NL80211_STA_INFO_MAX + 1];
	if (genlmsg_parse(nlmsg_hdr(msg), 0, attrs, NL80211_ATTR_MAX, NULL) < 0 ||
			!attrs[NL80211_ATTR_STA_INFO] ||
			nla_parse_nested(info, NL80211_STA_INFO_MAX, attrs[NL80211_ATTR_STA_INFO], NULL) < 0) {
		return NL_SKIP;
	}
	struct nlattr *signal = info[NL80211_STA_INFO_SIGNAL_AVG];
	if (!signal) {
		signal = info[NL80211_STA_INFO_SIGNAL];
	}
	if (signal && nla_len(signal) == 1) {
		*(int *)data = (int8_t)nla_get_u8(signal);
	}
	return NL_STOP;
}

static int station_dbm(unsigned int index) {
	int dbm = 0;
	struct nl_sock *sock = nl_socket_alloc();
	if (!sock) {
		return 0;
	}
	/* Bound the wait on the shell's event thread. */
	struct timeval timeout = { .tv_usec = 20000 };
	if (genl_connect(sock) == 0 &&
			setsockopt(nl_socket_get_fd(sock), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0) {
		int family = genl_ctrl_resolve(sock, "nl80211");
		struct nl_msg *msg = nlmsg_alloc();
		if (msg && family > 0 && genlmsg_put(msg, NL_AUTO_PORT, NL_AUTO_SEQ, family, 0,
				NLM_F_DUMP, NL80211_CMD_GET_STATION, 0) &&
				nla_put_u32(msg, NL80211_ATTR_IFINDEX, index) == 0 &&
				nl_socket_modify_cb(sock, NL_CB_VALID, NL_CB_CUSTOM, station_info, &dbm) == 0 &&
				nl_send_auto(sock, msg) >= 0) {
			nl_recvmsgs_default(sock);
		}
		if (msg) {
			nlmsg_free(msg);
		}
	}
	nl_socket_free(sock);
	return dbm;
}

static int signal_level(int dbm, int previous) {
	static const int thresholds[] = { -78, -68, -58 };
	int level = 1;
	for (int i = 0; i < 3; i++) {
		/* Two dB of hysteresis in each direction after the first sample. */
		int offset = !previous ? 0 : previous > i + 1 ? -2 : 2;
		if (dbm >= thresholds[i] + offset) {
			level++;
		}
	}
	return level;
}

static void wifi_text(void *data, char *buffer, size_t size) {
	static int level;
	FILE *carrier = fopen("/sys/class/net/wlan0/carrier", "r");
	bool connected = carrier && fgetc(carrier) == '1';
	if (carrier) {
		fclose(carrier);
	}
	if (!connected) {
		level = 0;
		return;
	}
	unsigned int index = if_nametoindex("wlan0");
	int dbm = index ? station_dbm(index) : 0;
	if (dbm < 0 && dbm >= -127) {
		level = signal_level(dbm, level);
	}
	/* Empty hides the icon, zero means connected with unknown strength. */
	snprintf(buffer, size, "%d", level);
}

static bool wifi_init(struct starry_host *host, const struct starry_host_api *api) {
	const struct starry_status_item item = {
		.size = sizeof(item),
		.id = "wifi",
		.side = STARRY_STATUS_RIGHT,
		.refresh_msec = 2000,
		.text = wifi_text,
	};
	return api->add_status_item(host, &item);
}

const struct starry_plugin starry_plugin = {
	.abi = STARRY_PLUGIN_ABI,
	.name = "wifi",
	.init = wifi_init,
};

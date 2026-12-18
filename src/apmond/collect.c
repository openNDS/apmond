/*
 * apmond data collection: node status, radios and Wi-Fi clients (nl80211), wired clients (bridge fdb)
 * Builds the REPORT plaintext described in docs/PROTOCOL.md section 6.
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <ctype.h>
#include <linux/neighbour.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>
#include <libubox/blobmsg_json.h>
#include <uci.h>

#include "apmond.h"

#define MAX_WIFI_MACS 512

/* ---------- small helpers ---------- */

static int read_line(const char *path, char *out, size_t out_len)
{
	FILE *f = fopen(path, "r");
	size_t n;

	if (f == NULL) {
		return -1;
	}
	if (fgets(out, (int)out_len, f) == NULL) {
		fclose(f);
		return -1;
	}
	fclose(f);

	n = strlen(out);
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) {
		out[n - 1] = '\0';
		n--;
	}
	return 0;
}

/* Default IPv4 route from /proc/net/route: outgoing interface and gateway */
int apmond_default_route(char *ifname, size_t ifname_len, char *gateway, size_t gw_len)
{
	FILE *f = fopen("/proc/net/route", "r");
	char line[256];
	int found = -1;

	if (f == NULL) {
		return -1;
	}

	while (fgets(line, sizeof(line), f) != NULL) {
		char iface[IFNAMSIZ];
		unsigned int dest;
		unsigned int gw;
		unsigned int flags;
		struct in_addr addr;

		if (sscanf(line, "%15s %x %x %x", iface, &dest, &gw, &flags) != 4) {
			continue;
		}
		if (dest != 0 || (flags & 0x2) == 0) {
			continue;
		}

		addr.s_addr = gw;
		snprintf(ifname, ifname_len, "%s", iface);
		inet_ntop(AF_INET, &addr, gateway, (socklen_t)gw_len);
		found = 0;
		break;
	}

	fclose(f);
	return found;
}

/* ---------- synchronous ubus call ---------- */

static void ubus_result_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct blob_attr **out = req->priv;

	(void)type;
	if (msg != NULL) {
		*out = blob_memdup(msg);
	}
}

int apmond_ubus_call(struct ubus_context *ctx, const char *object, const char *method,
		     struct blob_attr *msg, struct blob_attr **out)
{
	uint32_t id;

	*out = NULL;
	if (ctx == NULL) {
		return -1;
	}
	if (ubus_lookup_id(ctx, object, &id) != 0) {
		return -1;
	}
	if (ubus_invoke(ctx, id, method, msg, ubus_result_cb, out, 3000) != 0) {
		free(*out);
		*out = NULL;
		return -1;
	}
	if (*out == NULL) {
		return -1;
	}
	return 0;
}

/* ---------- node ---------- */

static void add_addresses(struct apmon_json *j, const char *device)
{
	struct ifaddrs *list = NULL;
	struct ifaddrs *ifa;
	char ula[INET6_ADDRSTRLEN] = "";

	if (getifaddrs(&list) != 0) {
		apmon_json_null(j, "node_ula");
		return;
	}

	apmon_json_open_array(j, "ipv4_addresses");
	for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
		char addr[INET_ADDRSTRLEN];
		char entry[32];
		int prefix = 0;
		uint32_t mask;

		if (ifa->ifa_addr == NULL || strcmp(ifa->ifa_name, device) != 0) {
			continue;
		}

		if (ifa->ifa_addr->sa_family == AF_INET6 && ula[0] == '\0') {
			struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)ifa->ifa_addr;

			if ((a6->sin6_addr.s6_addr[0] & 0xfe) == 0xfc) {
				inet_ntop(AF_INET6, &a6->sin6_addr, ula, sizeof(ula));
			}
			continue;
		}
		if (ifa->ifa_addr->sa_family != AF_INET) {
			continue;
		}

		inet_ntop(AF_INET, &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr, addr, sizeof(addr));
		if (ifa->ifa_netmask != NULL) {
			mask = ntohl(((struct sockaddr_in *)ifa->ifa_netmask)->sin_addr.s_addr);
			while (mask & 0x80000000u) {
				prefix++;
				mask <<= 1;
			}
		}
		snprintf(entry, sizeof(entry), "%s/%d", addr, prefix);
		apmon_json_string(j, NULL, entry);
	}
	apmon_json_close_array(j);

	if (apmond.node_ula[0] != '\0') {
		apmon_json_string(j, "node_ula", apmond.node_ula);
	} else if (ula[0] != '\0') {
		apmon_json_string(j, "node_ula", ula);
	} else {
		apmon_json_null(j, "node_ula");
	}

	freeifaddrs(list);
}

/* package_version, build_commit, running/installed sha256, restart_needed (null when unknown) */
static void add_identity(struct apmon_json *j)
{
	int restart;

	apmond_identity_refresh();
	apmon_json_string(j, "package_version", APMOND_PACKAGE_VERSION);
	apmon_json_string(j, "build_commit", APMOND_BUILD_COMMIT);
	if (apmond.running_sha256[0] != '\0') {
		apmon_json_string(j, "running_sha256", apmond.running_sha256);
	} else {
		apmon_json_null(j, "running_sha256");
	}
	if (apmond.installed_sha256[0] != '\0') {
		apmon_json_string(j, "installed_sha256", apmond.installed_sha256);
	} else {
		apmon_json_null(j, "installed_sha256");
	}
	restart = apmond_restart_needed();
	if (restart < 0) {
		apmon_json_null(j, "restart_needed");
	} else {
		apmon_json_bool(j, "restart_needed", restart);
	}
}

static void add_node(struct apmond *a, struct apmon_json *j)
{
	struct sysinfo si;
	struct statvfs vfs;
	char host[65] = "";
	char line[128];
	char release[64] = "";
	FILE *f;

	apmon_json_open_object(j, "node");
	apmon_json_string(j, "id", a->id_str);

	gethostname(host, sizeof(host) - 1);
	apmon_json_string(j, "hostname", host);

	if (read_line("/tmp/sysinfo/model", line, sizeof(line)) == 0) {
		apmon_json_string(j, "model", line);
	} else {
		apmon_json_null(j, "model");
	}

	apmon_json_string(j, "apmond_version", APMOND_VERSION);
	add_identity(j);

	f = fopen("/etc/openwrt_release", "r");
	if (f != NULL) {
		while (fgets(line, sizeof(line), f) != NULL) {
			if (sscanf(line, "DISTRIB_RELEASE='%63[^']'", release) == 1) {
				break;
			}
		}
		fclose(f);
	}
	if (release[0] != '\0') {
		apmon_json_string(j, "openwrt_release", release);
	} else {
		apmon_json_null(j, "openwrt_release");
	}

	if (a->role == ROLE_COLLECTOR) {
		apmon_json_string(j, "role", "collector");
	} else {
		apmon_json_string(j, "role", "peer");
	}

	if (sysinfo(&si) == 0) {
		double scale = 1.0 / (double)(1 << SI_LOAD_SHIFT);

		char load[16];
		int i;

		apmon_json_int(j, "uptime_s", si.uptime);
		/* as 1.x: two decimal strings, so the JSON shows 0.58, not 0.57999999999999996 */
		apmon_json_open_array(j, "load");
		for (i = 0; i < 3; i++) {
			snprintf(load, sizeof(load), "%.2f", (double)si.loads[i] * scale);
			apmon_json_string(j, NULL, load);
		}
		apmon_json_close_array(j);
		apmon_json_int(j, "free_ram_kb", (int64_t)si.freeram * si.mem_unit / 1024);
	}

	if (statvfs("/overlay", &vfs) == 0) {
		apmon_json_int(j, "free_flash_kb", (int64_t)vfs.f_bavail * (int64_t)vfs.f_frsize / 1024);
	} else {
		apmon_json_null(j, "free_flash_kb");
	}

	if (read_line("/sys/class/thermal/thermal_zone0/temp", line, sizeof(line)) == 0) {
		apmon_json_int(j, "cpu_temperature_c", atoi(line) / 1000);
	} else {
		apmon_json_null(j, "cpu_temperature_c");
	}

	if (read_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", line, sizeof(line)) == 0) {
		apmon_json_int(j, "cpu_frequency_mhz", atoi(line) / 1000);
	} else {
		apmon_json_null(j, "cpu_frequency_mhz");
	}

	add_addresses(j, a->cfg.netdev);
	apmon_json_bool(j, "default_passphrase", a->cfg.default_seed);
	apmon_json_close_object(j);
}

/* ---------- Wi-Fi: nl80211 (nl80211.c) and uci wireless ---------- */

#define MAX_WIFI_IFACES 32
#define MAX_STATIONS 256

struct wifi_macs {
	char mac[MAX_WIFI_MACS][18];
	int count;
	char ifnames[32][IFNAMSIZ];
	int if_count;
};

/* "vlan": N, or null when the port has no access VLAN */
static void json_vlan(struct apmon_json *j, int vid)
{
	if (vid > 0) {
		apmon_json_int(j, "vlan", vid);
	} else {
		apmon_json_null(j, "vlan");
	}
}

/* "vxlan": {"vni": N, "device": "vxlan0"} when the port is or shares a bridge with a vxlan device, else null */
static void json_vxlan(struct apmon_json *j, const char *port, uint64_t now_ms)
{
	uint32_t vni = 0;
	char device[IFNAMSIZ];

	if (!apmond_port_vxlan(port, now_ms, &vni, device, sizeof(device))) {
		apmon_json_null(j, "vxlan");
		return;
	}
	apmon_json_open_object(j, "vxlan");
	apmon_json_int(j, "vni", (int64_t)vni);
	apmon_json_string(j, "device", device);
	apmon_json_close_object(j);
}

static void json_flag_int(struct apmon_json *j, const char *key, unsigned int have, unsigned int flag, int64_t v)
{
	if (have & flag) {
		apmon_json_int(j, key, v);
	} else {
		apmon_json_null(j, key);
	}
}

/* What uci wireless says about one interface (matched by option ifname, which netifd and mesh11sd set) */
struct uci_wifi {
	int found;
	char encryption[32];
	char mesh_id[64];
	char htmode[16];
	char ssid[33];
};

static void uci_wifi_lookup(struct uci_context *ctx, struct uci_package *pkg, const char *ifname, struct uci_wifi *out)
{
	struct uci_element *e;

	memset(out, 0, sizeof(*out));
	if (ctx == NULL || pkg == NULL) {
		return;
	}
	uci_foreach_element(&pkg->sections, e) {
		struct uci_section *iface = uci_to_section(e);
		struct uci_section *radio = NULL;
		const char *v;

		if (strcmp(iface->type, "wifi-iface") != 0) {
			continue;
		}
		v = uci_lookup_option_string(ctx, iface, "ifname");
		if (v == NULL || strcmp(v, ifname) != 0) {
			continue;
		}
		out->found = 1;
		v = uci_lookup_option_string(ctx, iface, "encryption");
		if (v != NULL) {
			snprintf(out->encryption, sizeof(out->encryption), "%s", v);
		}
		v = uci_lookup_option_string(ctx, iface, "ssid");
		if (v != NULL) {
			snprintf(out->ssid, sizeof(out->ssid), "%s", v);
		}
		v = uci_lookup_option_string(ctx, iface, "mesh_id");
		if (v != NULL) {
			snprintf(out->mesh_id, sizeof(out->mesh_id), "%s", v);
		}
		v = uci_lookup_option_string(ctx, iface, "device");
		if (v != NULL) {
			radio = uci_lookup_section(ctx, pkg, v);
		}
		if (radio != NULL) {
			v = uci_lookup_option_string(ctx, radio, "htmode");
			if (v != NULL) {
				snprintf(out->htmode, sizeof(out->htmode), "%s", v);
			}
		}
		return;
	}
}

/* "encryption": the uci value (psk2, sae, sae-mixed, ...), "none" when unset, null if not in uci */
static void json_encryption(struct apmon_json *j, const struct uci_wifi *u)
{
	if (!u->found) {
		apmon_json_null(j, "encryption");
	} else if (u->encryption[0] == '\0') {
		apmon_json_string(j, "encryption", "none");
	} else {
		apmon_json_string(j, "encryption", u->encryption);
	}
}

/* phy name (phy0, or what the board renamed it to) from sysfs, else phy<wiphy index> */
static void phy_name(const struct apmon_wifi_iface *ifc, char *out, size_t len)
{
	char path[96];

	snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211/name", ifc->ifname);
	if (read_line(path, out, len) == 0 && out[0] != '\0') {
		return;
	}
	snprintf(out, len, "phy%d", ifc->wiphy);
}

static const int *wiphy_families(const struct apmond_wiphy_caps *caps, int wiphy)
{
	int i;

	for (i = 0; i < caps->count; i++) {
		if (caps->wiphy[i] == wiphy) {
			return caps->family[i];
		}
	}
	return NULL;
}

static int is_reported(const struct apmon_wifi_iface *ifc)
{
	if (ifc->iftype == NL80211_IFTYPE_AP || ifc->iftype == NL80211_IFTYPE_MESH_POINT) {
		return 1;
	}
	return 0;
}

static void add_wifi_client(struct apmon_json *j, const struct apmon_wifi_sta *sta, const struct apmon_wifi_iface *ap,
			    uint64_t now_ms, struct wifi_macs *macs)
{
	char mac[18];
	char bssid[18];

	apmon_mac_format(sta->mac, mac);
	if (macs->count < MAX_WIFI_MACS) {
		snprintf(macs->mac[macs->count], 18, "%s", mac);
		macs->count++;
	}

	apmon_json_open_object(j, NULL);
	apmon_json_string(j, "client_mac", mac);
	apmon_json_string(j, "kind", "wifi");
	if (ap->have_ssid) {
		apmon_json_string(j, "ap_ssid", ap->ssid);
	} else {
		apmon_json_null(j, "ap_ssid");
	}
	apmon_json_string(j, "ap_ifname", ap->ifname);
	if (ap->have_mac) {
		apmon_mac_format(ap->mac, bssid);
		apmon_json_string(j, "ap_bssid", bssid);
	} else {
		apmon_json_null(j, "ap_bssid");
	}
	json_vlan(j, apmond_port_vlan(ap->ifname, now_ms));
	json_vxlan(j, ap->ifname, now_ms);
	json_flag_int(j, "signal_avg_dbm", sta->have, APMON_STA_SIGNAL_AVG, sta->signal_avg);
	json_flag_int(j, "signal_dbm", sta->have, APMON_STA_SIGNAL, sta->signal);
	json_flag_int(j, "ack_signal_avg_dbm", sta->have, APMON_STA_ACK_SIGNAL_AVG, sta->ack_signal_avg);
	json_flag_int(j, "tx_bitrate_kbps", sta->have, APMON_STA_TX_RATE, sta->tx_rate_kbps);
	json_flag_int(j, "rx_bitrate_kbps", sta->have, APMON_STA_RX_RATE, sta->rx_rate_kbps);
	json_flag_int(j, "tx_bytes", sta->have, APMON_STA_TX_BYTES, (int64_t)sta->tx_bytes);
	json_flag_int(j, "rx_bytes", sta->have, APMON_STA_RX_BYTES, (int64_t)sta->rx_bytes);
	json_flag_int(j, "tx_retries", sta->have, APMON_STA_TX_RETRIES, sta->tx_retries);
	json_flag_int(j, "connected_s", sta->have, APMON_STA_CONNECTED, sta->connected_s);
	apmon_json_int(j, "inactive_ms", sta->inactive_ms);
	apmon_json_int(j, "last_seen", (int64_t)now_ms - sta->inactive_ms);
	apmon_json_close_object(j);
}

/*
 * Radio fields of the phy of ifs[first]: channel, frequency and txpower from the first
 * interface of the phy with a frequency; htmode = family + width, the family from the uci
 * htmode prefix (what the radio is configured for), else the wiphy capabilities for the band,
 * the width the widest any interface of the phy runs. uci htmode as is if nl80211 has no width.
 */
static void write_radio_fields(struct apmon_json *j, const struct apmon_wifi_iface *ifs, const int *rep, const int *group, int count,
			       int first, const char *phy, const char *const *phys, const struct uci_wifi *uw,
			       const struct apmond_wiphy_caps *caps)
{
	int src = -1;
	int width = -1;
	int family = -1;
	const char *uci_htmode = "";
	const int *fams;
	char htmode[16];
	int k;

	for (k = first; k < count; k++) {
		if (!rep[k] || strcmp(phys[k], phy) != 0 || group[k] != group[first]) {
			continue;
		}
		if (src < 0 && ifs[k].freq > 0) {
			src = k;
		}
		width = apmon_wider_width(width, ifs[k].width);
		if (uci_htmode[0] == '\0' && uw[k].htmode[0] != '\0') {
			uci_htmode = uw[k].htmode;
		}
	}

	family = apmon_htmode_family(uci_htmode);
	fams = wiphy_families(caps, ifs[first].wiphy);
	if (family < 0 && src >= 0 && fams != NULL) {
		int band = apmon_freq_band(ifs[src].freq);

		if (band >= 0 && band < APMON_BANDS) {
			family = fams[band];
		}
	}

	if (src >= 0) {
		apmon_json_int(j, "channel", apmon_freq_to_channel(ifs[src].freq));
		apmon_json_int(j, "frequency_mhz", ifs[src].freq);
	} else {
		apmon_json_null(j, "channel");
		apmon_json_null(j, "frequency_mhz");
	}
	if (apmon_htmode_string(family, width, htmode, sizeof(htmode)) == 0) {
		apmon_json_string(j, "htmode", htmode);
	} else if (uci_htmode[0] != '\0') {
		apmon_json_string(j, "htmode", uci_htmode);
	} else {
		apmon_json_null(j, "htmode");
	}
	if (src >= 0 && ifs[src].have_txpower) {
		apmon_json_int(j, "txpower_dbm", ifs[src].txpower_mbm / 100);
	} else {
		apmon_json_null(j, "txpower_dbm");
	}
}

struct wifi_state {
	struct apmon_wifi_iface ifs[MAX_WIFI_IFACES];
	struct uci_wifi uw[MAX_WIFI_IFACES];
	char phys[MAX_WIFI_IFACES][IFNAMSIZ];
	const char *phyp[MAX_WIFI_IFACES];
	int group[MAX_WIFI_IFACES];	/* apmon_wifi_radio_key: the radio of the phy */
	int rep[MAX_WIFI_IFACES];
	struct apmond_wiphy_caps caps;
	struct apmon_wifi_sta stas[MAX_STATIONS];
};

static struct blob_attr *blob_child(struct blob_attr *table, const char *name)
{
	struct blob_attr *cur;
	size_t rem;

	if (table == NULL) {
		return NULL;
	}
	blobmsg_for_each_attr(cur, table, rem) {
		if (strcmp(blobmsg_name(cur), name) == 0) {
			return cur;
		}
	}
	return NULL;
}

static void copy_child_string(struct blob_attr *table, const char *name, char *out, size_t len)
{
	struct blob_attr *a = blob_child(table, name);

	if (a != NULL && blobmsg_type(a) == BLOBMSG_TYPE_STRING) {
		snprintf(out, len, "%s", blobmsg_get_string(a));
	}
}

/*
 * netifd's live view (ubus network.wireless status): the config it applied, including
 * changes mesh11sd and others keep uncommitted in /tmp/.uci, which the jailed daemon cannot
 * read. Fills the uci_wifi of every interface it knows; the rest keep the /etc/config lookup.
 */
static void netifd_wifi_lookup(struct apmond *a, struct wifi_state *w, int count)
{
	struct blob_buf b;
	struct blob_attr *status = NULL;
	struct blob_attr *radio;
	size_t rem;

	memset(&b, 0, sizeof(b));
	blob_buf_init(&b, 0);
	apmond_ubus_call(a->ubus, "network.wireless", "status", b.head, &status);
	blob_buf_free(&b);
	if (status == NULL) {
		return;
	}
	blob_for_each_attr(radio, status, rem) {
		struct blob_attr *rconf = blob_child(radio, "config");
		struct blob_attr *ifaces = blob_child(radio, "interfaces");
		struct blob_attr *ifc;
		size_t irem;
		char htmode[16] = "";

		if (ifaces == NULL) {
			continue;
		}
		copy_child_string(rconf, "htmode", htmode, sizeof(htmode));
		blobmsg_for_each_attr(ifc, ifaces, irem) {
			struct blob_attr *conf = blob_child(ifc, "config");
			char ifname[IFNAMSIZ] = "";
			int i;

			copy_child_string(ifc, "ifname", ifname, sizeof(ifname));
			if (ifname[0] == '\0') {
				copy_child_string(conf, "ifname", ifname, sizeof(ifname));
			}
			for (i = 0; i < count; i++) {
				struct uci_wifi *u = &w->uw[i];

				if (strcmp(w->ifs[i].ifname, ifname) != 0) {
					continue;
				}
				memset(u, 0, sizeof(*u));
				u->found = 1;
				copy_child_string(conf, "encryption", u->encryption, sizeof(u->encryption));
				copy_child_string(conf, "mesh_id", u->mesh_id, sizeof(u->mesh_id));
				copy_child_string(conf, "ssid", u->ssid, sizeof(u->ssid));
				snprintf(u->htmode, sizeof(u->htmode), "%s", htmode);
			}
		}
	}
	free(status);
}

static struct blob_attr *blob_child_top(struct blob_attr *msg, const char *name)
{
	struct blob_attr *cur;
	size_t rem;

	if (msg == NULL) {
		return NULL;
	}
	blob_for_each_attr(cur, msg, rem) {
		if (strcmp(blobmsg_name(cur), name) == 0) {
			return cur;
		}
	}
	return NULL;
}

/*
 * IPv4 address of the lan's upstream router as netifd knows it (ubus network.interface.lan):
 * the DHCP server, else the nexthop of its default route. On a mesh peer the kernel default
 * route can be on another device (mesh11sd's br-tun69); the collector is on the lan.
 */
int apmond_lan_gateway(struct ubus_context *ctx, char *out, size_t len)
{
	struct blob_buf b;
	struct blob_attr *status = NULL;
	struct blob_attr *routes;
	struct blob_attr *r;
	size_t rem;
	int ret = -1;

	out[0] = '\0';
	memset(&b, 0, sizeof(b));
	blob_buf_init(&b, 0);
	apmond_ubus_call(ctx, "network.interface.lan", "status", b.head, &status);
	blob_buf_free(&b);
	if (status == NULL) {
		return -1;
	}
	copy_child_string(blob_child_top(status, "data"), "dhcpserver", out, len);
	if (out[0] != '\0') {
		ret = 0;
	}
	routes = blob_child_top(status, "route");
	if (ret != 0 && routes != NULL) {
		blobmsg_for_each_attr(r, routes, rem) {
			char target[48] = "";

			copy_child_string(r, "target", target, sizeof(target));
			if (strcmp(target, "0.0.0.0") != 0) {
				continue;
			}
			copy_child_string(r, "nexthop", out, len);
			if (out[0] != '\0' && strcmp(out, "0.0.0.0") != 0) {
				ret = 0;
				break;
			}
		}
	}
	free(status);
	return ret;
}


/* An interface whose radio is unknown (no mask, no frequency: down) joins its phy's first radio */
static void resolve_unknown_groups(struct wifi_state *w, int count)
{
	int i;
	int k;

	for (i = 0; i < count; i++) {
		if (w->group[i] != -1) {
			continue;
		}
		for (k = 0; k < count; k++) {
			if (w->group[k] != -1 && strcmp(w->phys[k], w->phys[i]) == 0) {
				w->group[i] = w->group[k];
				break;
			}
		}
	}
}

static int same_radio(const struct wifi_state *w, int a, int b)
{
	if (strcmp(w->phys[a], w->phys[b]) != 0) {
		return 0;
	}
	return w->group[a] == w->group[b];
}


/*
 * "radio": the radio index of a multi-radio wiphy (null when the kernel gives no radio mask),
 * "band": 2g/5g/6g/60g from the first interface of the radio with a frequency.
 */
static void write_radio_id(struct apmon_json *j, const struct wifi_state *w, int first, int count)
{
	const char *band = NULL;
	int idx = apmon_wifi_radio_index(w->group[first]);
	int k;

	if (idx >= 0) {
		apmon_json_int(j, "radio", idx);
	} else {
		apmon_json_null(j, "radio");
	}
	for (k = first; k < count && band == NULL; k++) {
		if (w->rep[k] && same_radio(w, k, first)) {
			band = apmon_band_name(w->ifs[k].freq);
		}
	}
	if (band != NULL) {
		apmon_json_string(j, "band", band);
	} else {
		apmon_json_null(j, "band");
	}
}

static void write_iface(struct apmon_json *j, struct wifi_state *w, int k, uint64_t now_ms)
{
	const struct apmon_wifi_iface *ifc = &w->ifs[k];
	char bssid[18];

	apmon_json_open_object(j, NULL);
	apmon_json_string(j, "ifname", ifc->ifname);
	if (ifc->iftype == NL80211_IFTYPE_MESH_POINT) {
		if (w->uw[k].mesh_id[0] != '\0') {
			apmon_json_string(j, "mesh_id", w->uw[k].mesh_id);
		} else {
			apmon_json_null(j, "mesh_id");
		}
	} else if (ifc->have_ssid) {
		apmon_json_string(j, "ssid", ifc->ssid);
	} else if (w->uw[k].ssid[0] != '\0') {
		apmon_json_string(j, "ssid", w->uw[k].ssid);
	} else {
		apmon_json_null(j, "ssid");
	}
	if (ifc->have_mac) {
		apmon_mac_format(ifc->mac, bssid);
		apmon_json_string(j, "bssid", bssid);
	} else {
		apmon_json_null(j, "bssid");
	}
	json_encryption(j, &w->uw[k]);
	json_vlan(j, apmond_port_vlan(ifc->ifname, now_ms));
	json_vxlan(j, ifc->ifname, now_ms);
	apmon_json_close_object(j);
}

/*
 * One "radios" entry per phy, with its AP interfaces under "aps" and mesh points under "mesh";
 * stations of the APs go to the clients writer (mesh peers are nodes, not clients).
 */
static void add_wifi(struct apmond *a, struct apmon_json *j, struct apmon_json *clients, uint64_t now_ms,
		     struct wifi_macs *macs)
{
	struct wifi_state *w = calloc(1, sizeof(*w));
	struct uci_context *ctx;
	struct uci_package *pkg = NULL;
	int count = 0;
	int i;
	int k;

	apmon_json_open_array(j, "radios");
	if (w == NULL) {
		apmon_json_close_array(j);
		return;
	}
	apmond_nl80211_snapshot(w->ifs, MAX_WIFI_IFACES, &count, &w->caps);

	ctx = uci_alloc_context();
	if (ctx != NULL && (uci_load(ctx, "wireless", &pkg) != UCI_OK)) {
		pkg = NULL;
	}
	for (i = 0; i < count; i++) {
		w->rep[i] = is_reported(&w->ifs[i]);
		phy_name(&w->ifs[i], w->phys[i], sizeof(w->phys[i]));
		w->phyp[i] = w->phys[i];
		w->group[i] = apmon_wifi_radio_key(w->ifs[i].radio_mask, w->ifs[i].freq);
		if (w->rep[i]) {
			uci_wifi_lookup(ctx, pkg, w->ifs[i].ifname, &w->uw[i]);
		}
	}
	if (pkg != NULL) {
		uci_unload(ctx, pkg);
	}
	if (ctx != NULL) {
		uci_free_context(ctx);
	}
	netifd_wifi_lookup(a, w, count);
	resolve_unknown_groups(w, count);

	for (i = 0; i < count; i++) {
		int first_of_phy = 1;

		if (!w->rep[i]) {
			continue;
		}
		for (k = 0; k < i; k++) {
			if (w->rep[k] && same_radio(w, k, i)) {
				first_of_phy = 0;
			}
		}
		if (!first_of_phy) {
			continue;
		}

		apmon_json_open_object(j, NULL);
		apmon_json_string(j, "phy", w->phys[i]);
		write_radio_id(j, w, i, count);
		write_radio_fields(j, w->ifs, w->rep, w->group, count, i, w->phys[i], w->phyp, w->uw, &w->caps);
		apmon_json_open_array(j, "aps");
		for (k = i; k < count; k++) {
			if (w->ifs[k].iftype == NL80211_IFTYPE_AP && same_radio(w, k, i)) {
				write_iface(j, w, k, now_ms);
			}
		}
		apmon_json_close_array(j);
		apmon_json_open_array(j, "mesh");
		for (k = i; k < count; k++) {
			if (w->ifs[k].iftype == NL80211_IFTYPE_MESH_POINT && same_radio(w, k, i)) {
				write_iface(j, w, k, now_ms);
			}
		}
		apmon_json_close_array(j);
		apmon_json_close_object(j);
	}

	for (i = 0; i < count; i++) {
		int n;

		if (w->ifs[i].iftype != NL80211_IFTYPE_AP) {
			continue;
		}
		if (macs->if_count < 32) {
			snprintf(macs->ifnames[macs->if_count], IFNAMSIZ, "%s", w->ifs[i].ifname);
			macs->if_count++;
		}
		n = apmond_nl80211_stations(w->ifs[i].ifindex, w->stas, MAX_STATIONS);
		for (k = 0; k < n; k++) {
			add_wifi_client(clients, &w->stas[k], &w->ifs[i], now_ms, macs);
		}
	}

	apmon_json_close_array(j);
	free(w);
}

/* ---------- wired clients: bridge forwarding database ---------- */

struct fdb_entry {
	uint8_t mac[6];
	uint8_t port_no;
	uint8_t is_local;
	uint32_t ageing_timer_value;   /* clock_t, centiseconds */
	uint8_t port_hi;
	uint8_t pad0;
	uint16_t unused;
};

static int is_wifi_mac_or_if(struct wifi_macs *macs, const char *mac, const char *port)
{
	int i;

	for (i = 0; i < macs->count; i++) {
		if (strcmp(macs->mac[i], mac) == 0) {
			return 1;
		}
	}
	for (i = 0; i < macs->if_count; i++) {
		if (strcmp(macs->ifnames[i], port) == 0) {
			return 1;
		}
	}
	return 0;
}

/* ---------- wired link speed ---------- */

#define SPEED_CACHE_SIZE 8
#define SPEED_CACHE_MS (300 * 1000)

struct speed_cache {
	char ifname[IFNAMSIZ];
	int speed;
	uint64_t at_ms;
};

static struct speed_cache speed_cache[SPEED_CACHE_SIZE];

/* First line of a command's output (popen, so only for the occasional swconfig refresh) */
static int command_output(const char *cmd, char *out, size_t len)
{
	FILE *p = popen(cmd, "r");
	size_t got;

	out[0] = '\0';
	if (p == NULL) {
		return -1;
	}
	got = fread(out, 1, len - 1, p);
	out[got] = '\0';
	pclose(p);
	if (got == 0) {
		return -1;
	}
	return 0;
}

/* VLAN id of a VLAN interface: /proc/net/vlan/<if>, else the .N suffix */
static int vlan_id(const char *ifname)
{
	char path[128];
	char line[256];
	const char *dot;
	FILE *f;
	int vid = -1;

	snprintf(path, sizeof(path), "/proc/net/vlan/%s", ifname);
	f = fopen(path, "r");
	if (f != NULL) {
		while (fgets(line, sizeof(line), f) != NULL) {
			char *v = strstr(line, "VID:");

			if (v != NULL) {
				vid = atoi(v + 4);
				break;
			}
		}
		fclose(f);
	}
	if (vid > 0) {
		return vid;
	}
	dot = strrchr(ifname, '.');
	if (dot != NULL && dot[1] >= '0' && dot[1] <= '9') {
		vid = atoi(dot + 1);
	}
	return vid;
}

/*
 * As apmond 1.x swconfig_vlan_speed: the speed of the untagged switch ports of the VLAN that are up.
 * Several up ports (no MAC to port map without the ARL table): the highest speed.
 */
static int swconfig_vlan_speed(int vid)
{
	static char sw[32];
	char cmd[128];
	char ports[256];
	char *tok;
	char *save = NULL;
	int best = 0;

	if (access("/sbin/swconfig", X_OK) != 0) {
		return 0;
	}
	if (sw[0] == '\0') {
		char list[256];
		char *found;

		snprintf(sw, sizeof(sw), "switch0");
		if (command_output("swconfig list 2>/dev/null", list, sizeof(list)) == 0) {
			found = strstr(list, "Found: ");
			if (found != NULL) {
				sscanf(found + 7, "%31s", sw);
			}
		}
	}

	snprintf(cmd, sizeof(cmd), "swconfig dev %s vlan %d get ports 2>/dev/null", sw, vid);
	if (command_output(cmd, ports, sizeof(ports)) != 0) {
		return 0;
	}

	for (tok = strtok_r(ports, " \n", &save); tok != NULL; tok = strtok_r(NULL, " \n", &save)) {
		char link[256];
		char *s;
		size_t i;
		int tagged = 0;
		int speed;

		for (i = 0; tok[i] != '\0'; i++) {
			if (tok[i] < '0' || tok[i] > '9') {
				tagged = 1;
			}
		}
		if (tagged) {
			continue;
		}
		snprintf(cmd, sizeof(cmd), "swconfig dev %s port %s get link 2>/dev/null", sw, tok);
		if (command_output(cmd, link, sizeof(link)) != 0) {
			continue;
		}
		if (strstr(link, "link:up") == NULL) {
			continue;
		}
		s = strstr(link, "speed:");
		if (s == NULL) {
			continue;
		}
		speed = atoi(s + 6);
		if (speed > best) {
			best = speed;
		}
	}
	return best;
}

/* Mb/s of a wired port, 0 if unknown: sysfs, else swconfig (cached for 5 minutes per interface) */
static int link_speed(const char *ifname, uint64_t now_ms)
{
	char path[128];
	char text[16];
	struct speed_cache *slot = NULL;
	int vid;
	int i;

	if (ifname[0] == '\0') {
		return 0;
	}
	snprintf(path, sizeof(path), "/sys/class/net/%s/speed", ifname);
	if (read_line(path, text, sizeof(text)) == 0 && atoi(text) > 0) {
		return atoi(text);
	}

	for (i = 0; i < SPEED_CACHE_SIZE; i++) {
		if (strcmp(speed_cache[i].ifname, ifname) == 0) {
			slot = &speed_cache[i];
			break;
		}
		if (slot == NULL && speed_cache[i].ifname[0] == '\0') {
			slot = &speed_cache[i];
		}
	}
	if (slot == NULL) {
		slot = &speed_cache[0];
	}
	if (strcmp(slot->ifname, ifname) == 0 && now_ms - slot->at_ms < SPEED_CACHE_MS) {
		return slot->speed;
	}

	snprintf(slot->ifname, sizeof(slot->ifname), "%s", ifname);
	slot->at_ms = now_ms;
	slot->speed = 0;
	vid = vlan_id(ifname);
	if (vid > 0) {
		slot->speed = swconfig_vlan_speed(vid);
	}
	return slot->speed;
}

/* ---------- wired clients: multi-bridge discovery, port classification, uplink & shared ---------- */

#define MAX_MAC_SET 128
#define MAX_LINK_KINDS 128
#define MAX_GW_ROUTES 32
#define MAX_GW_MACS 32
#define MAX_BRIDGE_PORTS 64

struct mac_set {
	char mac[MAX_MAC_SET][18];
	int count;
};

static int mac_set_has(const struct mac_set *set, const char *mac)
{
	int i;

	for (i = 0; i < set->count; i++) {
		if (strcmp(set->mac[i], mac) == 0) {
			return 1;
		}
	}
	return 0;
}

static void mac_set_add(struct mac_set *set, const char *mac)
{
	if (mac == NULL || strlen(mac) != 17 || set->count >= MAX_MAC_SET) {
		return;
	}
	if (mac_set_has(set, mac)) {
		return;
	}
	snprintf(set->mac[set->count], 18, "%s", mac);
	set->count++;
}

static void collect_local_macs(struct apmond *a, struct mac_set *local)
{
	DIR *d;
	struct dirent *de;

	local->count = 0;
	if (a->id_str[0] != '\0') {
		mac_set_add(local, a->id_str);
	}

	d = opendir("/sys/class/net");
	if (d == NULL) {
		return;
	}
	while ((de = readdir(d)) != NULL) {
		char path[320];
		char line[32];
		uint8_t raw[APMON_ID_LEN];
		char mac[18];
		int all_zero = 1;
		int i;

		if (de->d_name[0] == '.') {
			continue;
		}
		snprintf(path, sizeof(path), "/sys/class/net/%s/address", de->d_name);
		if (read_line(path, line, sizeof(line)) != 0 || strlen(line) != 17) {
			continue;
		}
		if (apmon_mac_parse(line, raw) != 0) {
			continue;
		}
		for (i = 0; i < APMON_ID_LEN; i++) {
			if (raw[i] != 0) {
				all_zero = 0;
				break;
			}
		}
		if (all_zero || (raw[0] & 0x01) != 0) {
			continue;
		}
		apmon_mac_format(raw, mac);
		mac_set_add(local, mac);
	}
	closedir(d);
}

struct link_kind_entry {
	char ifname[IFNAMSIZ];
	char kind[32];
};

struct link_kinds {
	struct link_kind_entry entries[MAX_LINK_KINDS];
	int count;
};

static const char *link_kind_find(const struct link_kinds *lk, const char *ifname)
{
	int i;

	for (i = 0; i < lk->count; i++) {
		if (strcmp(lk->entries[i].ifname, ifname) == 0) {
			return lk->entries[i].kind;
		}
	}
	return "";
}

static void rtnetlink_link_kinds(struct link_kinds *lk)
{
	struct {
		struct nlmsghdr nh;
		struct ifinfomsg ifi;
	} req;
	struct sockaddr_nl sa;
	char buf[16384];
	int fd;
	int done = 0;

	lk->count = 0;
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0) {
		return;
	}
	memset(&req, 0, sizeof(req));
	req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
	req.nh.nlmsg_type = RTM_GETLINK;
	req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.ifi.ifi_family = AF_UNSPEC;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (sendto(fd, &req, req.nh.nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return;
	}

	while (!done) {
		struct nlmsghdr *nh;
		ssize_t got = recv(fd, buf, sizeof(buf), 0);
		int left;

		if (got <= 0) {
			break;
		}
		left = (int)got;
		for (nh = (struct nlmsghdr *)buf; NLMSG_OK(nh, left); nh = NLMSG_NEXT(nh, left)) {
			struct ifinfomsg *ifi;
			struct rtattr *rta;
			int rlen;
			char name[IFNAMSIZ] = "";
			char kind[32] = "";

			if (nh->nlmsg_type == NLMSG_DONE || nh->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			if (nh->nlmsg_type != RTM_NEWLINK) {
				continue;
			}
			ifi = NLMSG_DATA(nh);
			rlen = (int)IFLA_PAYLOAD(nh);
			for (rta = IFLA_RTA(ifi); RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
				if (rta->rta_type == IFLA_IFNAME) {
					snprintf(name, sizeof(name), "%s", (const char *)RTA_DATA(rta));
				} else if (rta->rta_type == IFLA_LINKINFO) {
					struct rtattr *sub;
					int slen = (int)RTA_PAYLOAD(rta);

					for (sub = RTA_DATA(rta); RTA_OK(sub, slen); sub = RTA_NEXT(sub, slen)) {
						if (sub->rta_type == IFLA_INFO_KIND) {
							snprintf(kind, sizeof(kind), "%s",
								 (const char *)RTA_DATA(sub));
						}
					}
				}
			}
			if (name[0] != '\0' && kind[0] != '\0' && lk->count < MAX_LINK_KINDS) {
				snprintf(lk->entries[lk->count].ifname, IFNAMSIZ, "%s", name);
				snprintf(lk->entries[lk->count].kind, 32, "%s", kind);
				lk->count++;
			}
		}
	}
	close(fd);
}

static void read_uevent_devtype(const char *ifname, char *out, size_t out_len)
{
	char path[128];
	char line[128];
	FILE *f;

	out[0] = '\0';
	snprintf(path, sizeof(path), "/sys/class/net/%s/uevent", ifname);
	f = fopen(path, "r");
	if (f == NULL) {
		return;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, "DEVTYPE=", 8) == 0) {
			size_t n;

			snprintf(out, out_len, "%s", line + 8);
			n = strlen(out);
			while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) {
				out[n - 1] = '\0';
				n--;
			}
			break;
		}
	}
	fclose(f);
}

static int resolve_vlan_lower(const char *port, char *out, size_t out_len)
{
	char path[128];
	struct dirent *de;
	DIR *d;
	FILE *f;
	const char *dot;

	out[0] = '\0';
	snprintf(path, sizeof(path), "/sys/class/net/%s", port);
	d = opendir(path);
	if (d != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (strncmp(de->d_name, "lower_", 6) == 0 && de->d_name[6] != '\0') {
				snprintf(out, out_len, "%s", de->d_name + 6);
				closedir(d);
				return 0;
			}
		}
		closedir(d);
	}

	snprintf(path, sizeof(path), "/proc/net/vlan/%s", port);
	f = fopen(path, "r");
	if (f != NULL) {
		char line[256];

		while (fgets(line, sizeof(line), f) != NULL) {
			char *dev = strstr(line, "Device:");

			if (dev != NULL) {
				if (sscanf(dev + 7, "%15s", out) == 1) {
					fclose(f);
					return 0;
				}
			}
		}
		fclose(f);
	}

	dot = strrchr(port, '.');
	if (dot != NULL && dot > port && (size_t)(dot - port) < out_len) {
		memcpy(out, port, (size_t)(dot - port));
		out[dot - port] = '\0';
		return 0;
	}
	return -1;
}

static int is_wired_client_port(const char *port, const struct link_kinds *lk, int depth)
{
	char path[160];
	char text[32];
	char devtype[32];
	struct stat st;
	int arphrd = -1;
	int is_wireless = 0;
	int has_device = 0;
	int cls;

	if (port == NULL || port[0] == '\0') {
		return 0;
	}
	snprintf(path, sizeof(path), "/sys/class/net/%s/type", port);
	if (read_line(path, text, sizeof(text)) == 0) {
		arphrd = atoi(text);
	}
	snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", port);
	if (stat(path, &st) == 0) {
		is_wireless = 1;
	}
	if (!is_wireless) {
		snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", port);
		if (stat(path, &st) == 0) {
			is_wireless = 1;
		}
	}
	read_uevent_devtype(port, devtype, sizeof(devtype));
	snprintf(path, sizeof(path), "/sys/class/net/%s/device", port);
	if (stat(path, &st) == 0) {
		has_device = 1;
	}

	cls = apmon_classify_port(arphrd, is_wireless, devtype, link_kind_find(lk, port), has_device);
	if (cls == APMON_PORT_WIRED) {
		return 1;
	}
	if (cls == APMON_PORT_VLAN && depth == 0) {
		char lower[IFNAMSIZ];

		if (resolve_vlan_lower(port, lower, sizeof(lower)) == 0 && strcmp(lower, port) != 0) {
			return is_wired_client_port(lower, lk, 1);
		}
	}
	return 0;
}

static int is_bridge_dev(const char *ifname)
{
	char path[128];
	struct stat st;

	snprintf(path, sizeof(path), "/sys/class/net/%s/bridge", ifname);
	return stat(path, &st) == 0;
}

static void dev_to_bridge(const char *ifname, char *out, size_t out_len)
{
	char base[IFNAMSIZ];
	char *dot;

	out[0] = '\0';
	if (ifname == NULL || ifname[0] == '\0') {
		return;
	}
	if (is_bridge_dev(ifname)) {
		snprintf(out, out_len, "%s", ifname);
		return;
	}
	snprintf(base, sizeof(base), "%s", ifname);
	dot = strchr(base, '.');
	if (dot != NULL) {
		*dot = '\0';
		if (is_bridge_dev(base)) {
			snprintf(out, out_len, "%s", base);
		}
	}
}

struct gw_route_entry {
	int oif;
	int family;
	uint8_t addr[16];
	char bridge[IFNAMSIZ];
};

struct gw_mac_entry {
	char bridge[IFNAMSIZ];
	char mac[18];
};

struct gw_info {
	int has_any_gateway;
	struct gw_route_entry routes[MAX_GW_ROUTES];
	int route_count;
	struct gw_mac_entry gw_macs[MAX_GW_MACS];
	int gw_mac_count;
	struct mac_set peer_node_macs;
};

static int bridge_has_gw_route(const struct gw_info *gw, const char *bridge)
{
	int i;

	for (i = 0; i < gw->route_count; i++) {
		if (strcmp(gw->routes[i].bridge, bridge) == 0) {
			return 1;
		}
	}
	return 0;
}

static int is_gw_mac_on_bridge(const struct gw_info *gw, const char *bridge, const char *mac)
{
	int i;

	for (i = 0; i < gw->gw_mac_count; i++) {
		if (strcmp(gw->gw_macs[i].bridge, bridge) == 0 && strcmp(gw->gw_macs[i].mac, mac) == 0) {
			return 1;
		}
	}
	return 0;
}

static void dump_default_routes(int family, struct gw_info *gw)
{
	struct {
		struct nlmsghdr nh;
		struct rtmsg rt;
	} req;
	struct sockaddr_nl sa;
	char buf[8192];
	int fd;
	int done = 0;
	size_t alen = (family == AF_INET) ? 4 : 16;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0) {
		return;
	}
	memset(&req, 0, sizeof(req));
	req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
	req.nh.nlmsg_type = RTM_GETROUTE;
	req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.rt.rtm_family = (unsigned char)family;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (sendto(fd, &req, req.nh.nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return;
	}

	while (!done) {
		struct nlmsghdr *nh;
		ssize_t got = recv(fd, buf, sizeof(buf), 0);
		int left;

		if (got <= 0) {
			break;
		}
		left = (int)got;
		for (nh = (struct nlmsghdr *)buf; NLMSG_OK(nh, left); nh = NLMSG_NEXT(nh, left)) {
			struct rtmsg *rt;
			struct rtattr *rta;
			int rlen;
			int oif = 0;
			uint8_t gw_addr[16];
			int have_gw = 0;
			char name[IF_NAMESIZE];
			char bridge[IFNAMSIZ];
			int i;
			int dup = 0;

			if (nh->nlmsg_type == NLMSG_DONE || nh->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			if (nh->nlmsg_type != RTM_NEWROUTE) {
				continue;
			}
			rt = NLMSG_DATA(nh);
			if (rt->rtm_type != RTN_UNICAST || rt->rtm_dst_len != 0 || rt->rtm_table == RT_TABLE_LOCAL) {
				continue;
			}
			rlen = (int)RTM_PAYLOAD(nh);
			for (rta = RTM_RTA(rt); RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
				if (rta->rta_type == RTA_OIF && RTA_PAYLOAD(rta) == sizeof(int)) {
					memcpy(&oif, RTA_DATA(rta), sizeof(int));
				} else if (rta->rta_type == RTA_GATEWAY && RTA_PAYLOAD(rta) == alen) {
					memcpy(gw_addr, RTA_DATA(rta), alen);
					have_gw = 1;
				}
			}
			if (!have_gw || oif <= 0 || if_indextoname((unsigned int)oif, name) == NULL) {
				continue;
			}
			gw->has_any_gateway = 1;
			dev_to_bridge(name, bridge, sizeof(bridge));
			if (bridge[0] == '\0' || gw->route_count >= MAX_GW_ROUTES) {
				continue;
			}
			for (i = 0; i < gw->route_count; i++) {
				if (gw->routes[i].oif == oif && gw->routes[i].family == family &&
				    memcmp(gw->routes[i].addr, gw_addr, alen) == 0) {
					dup = 1;
					break;
				}
			}
			if (!dup) {
				gw->routes[gw->route_count].oif = oif;
				gw->routes[gw->route_count].family = family;
				memcpy(gw->routes[gw->route_count].addr, gw_addr, alen);
				snprintf(gw->routes[gw->route_count].bridge, IFNAMSIZ, "%s", bridge);
				gw->route_count++;
			}
		}
	}
	close(fd);
}

static void collect_gateways_and_peers(struct apmond *a, struct gw_info *gw)
{
	struct {
		struct nlmsghdr nh;
		struct ndmsg ndm;
	} req;
	struct sockaddr_nl sa;
	char buf[16384];
	int fd;
	int done = 0;
	int coll_family = 0;
	uint8_t coll_addr[16];
	int have_router_ula = 0;
	uint8_t router_ula_addr[16];

	memset(gw, 0, sizeof(*gw));
	dump_default_routes(AF_INET, gw);
	dump_default_routes(AF_INET6, gw);

	if (a->collector_addr[0] != '\0') {
		if (inet_pton(AF_INET, a->collector_addr, coll_addr) == 1) {
			coll_family = AF_INET;
		} else if (inet_pton(AF_INET6, a->collector_addr, coll_addr) == 1) {
			coll_family = AF_INET6;
		}
	}
	if (a->router_ula[0] != '\0' && inet_pton(AF_INET6, a->router_ula, router_ula_addr) == 1) {
		have_router_ula = 1;
	}

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0) {
		return;
	}
	memset(&req, 0, sizeof(req));
	req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ndmsg));
	req.nh.nlmsg_type = RTM_GETNEIGH;
	req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.ndm.ndm_family = AF_UNSPEC;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (sendto(fd, &req, req.nh.nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return;
	}

	while (!done) {
		struct nlmsghdr *nh;
		ssize_t got = recv(fd, buf, sizeof(buf), 0);
		int left;

		if (got <= 0) {
			break;
		}
		left = (int)got;
		for (nh = (struct nlmsghdr *)buf; NLMSG_OK(nh, left); nh = NLMSG_NEXT(nh, left)) {
			struct ndmsg *ndm;
			struct rtattr *rta;
			int rlen;
			const uint8_t *dst = NULL;
			size_t dst_len = 0;
			const uint8_t *lladdr = NULL;
			char mac[18];
			int i;

			if (nh->nlmsg_type == NLMSG_DONE || nh->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			if (nh->nlmsg_type != RTM_NEWNEIGH) {
				continue;
			}
			ndm = NLMSG_DATA(nh);
			if (ndm->ndm_family != AF_INET && ndm->ndm_family != AF_INET6) {
				continue;
			}
			if ((ndm->ndm_state & (NUD_REACHABLE | NUD_STALE | NUD_DELAY | NUD_PROBE | NUD_PERMANENT)) == 0) {
				continue;
			}
			rlen = (int)RTM_PAYLOAD(nh);
			for (rta = RTM_RTA(ndm); RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
				if (rta->rta_type == NDA_DST) {
					dst = RTA_DATA(rta);
					dst_len = RTA_PAYLOAD(rta);
				} else if (rta->rta_type == NDA_LLADDR && RTA_PAYLOAD(rta) == APMON_ID_LEN) {
					lladdr = RTA_DATA(rta);
				}
			}
			if (dst == NULL || lladdr == NULL) {
				continue;
			}
			if ((ndm->ndm_family == AF_INET && dst_len != 4) ||
			    (ndm->ndm_family == AF_INET6 && dst_len != 16)) {
				continue;
			}
			apmon_mac_format(lladdr, mac);

			for (i = 0; i < gw->route_count; i++) {
				if (gw->routes[i].oif == ndm->ndm_ifindex &&
				    gw->routes[i].family == ndm->ndm_family &&
				    memcmp(gw->routes[i].addr, dst, dst_len) == 0) {
					if (!is_gw_mac_on_bridge(gw, gw->routes[i].bridge, mac) &&
					    gw->gw_mac_count < MAX_GW_MACS) {
						snprintf(gw->gw_macs[gw->gw_mac_count].bridge, IFNAMSIZ, "%s",
							 gw->routes[i].bridge);
						snprintf(gw->gw_macs[gw->gw_mac_count].mac, 18, "%s", mac);
						gw->gw_mac_count++;
					}
				}
			}

			if (coll_family == ndm->ndm_family && memcmp(coll_addr, dst, dst_len) == 0) {
				mac_set_add(&gw->peer_node_macs, mac);
			}
			if (have_router_ula && ndm->ndm_family == AF_INET6 &&
			    memcmp(router_ula_addr, dst, 16) == 0) {
				mac_set_add(&gw->peer_node_macs, mac);
			}
		}
	}
	close(fd);
}

static int port_in_list(char list[][16], int count, const char *port)
{
	int i;

	for (i = 0; i < count; i++) {
		if (strcmp(list[i], port) == 0) {
			return 1;
		}
	}
	return 0;
}

struct bridge_port_info {
	unsigned int port_no;
	char name[IFNAMSIZ];
	int is_wired;
	int is_uplink;
	int is_shared;
	int forced_include;
	int forced_ignore;
};

static int load_bridge_ports(struct apmond *a, const char *bridge, const struct link_kinds *lk,
			     struct bridge_port_info *ports, int max)
{
	char path[512];
	char line[32];
	struct dirent *de;
	DIR *d;
	int count = 0;

	snprintf(path, sizeof(path), "/sys/class/net/%s/brif", bridge);
	d = opendir(path);
	if (d == NULL) {
		return 0;
	}
	while ((de = readdir(d)) != NULL && count < max) {
		if (de->d_name[0] == '.') {
			continue;
		}
		snprintf(path, sizeof(path), "/sys/class/net/%s/brif/%s/port_no", bridge, de->d_name);
		if (read_line(path, line, sizeof(line)) != 0) {
			continue;
		}
		memset(&ports[count], 0, sizeof(ports[count]));
		ports[count].port_no = (unsigned int)strtoul(line, NULL, 0);
		snprintf(ports[count].name, IFNAMSIZ, "%s", de->d_name);
		ports[count].forced_ignore = port_in_list(a->cfg.wired_ignore_ports,
							  a->cfg.wired_ignore_port_count, de->d_name);
		ports[count].forced_include = port_in_list(a->cfg.wired_ports,
							   a->cfg.wired_port_count, de->d_name);
		ports[count].is_wired = is_wired_client_port(de->d_name, lk, 0);
		count++;
	}
	closedir(d);
	return count;
}

static struct bridge_port_info *find_bridge_port(struct bridge_port_info *ports, int count, unsigned int port_no)
{
	int i;

	for (i = 0; i < count; i++) {
		if (ports[i].port_no == port_no) {
			return &ports[i];
		}
	}
	return NULL;
}

static void scan_bridge_wired(struct apmond *a, const char *bridge, const char *default_bridge,
			      const struct link_kinds *lk, const struct gw_info *gw,
			      const struct mac_set *local_macs, struct wifi_macs *macs,
			      struct apmon_json *clients, uint64_t now_ms)
{
	char path[128];
	FILE *f;
	struct fdb_entry *entries = NULL;
	size_t count = 0;
	size_t cap = 0;
	struct fdb_entry e;
	struct bridge_port_info ports[MAX_BRIDGE_PORTS];
	int port_count;
	int found_uplink = 0;
	int is_default_bridge = (strcmp(bridge, default_bridge) == 0);
	int has_gw_route = bridge_has_gw_route(gw, bridge);
	int conservative;
	struct mac_set emitted;
	size_t i;

	snprintf(path, sizeof(path), "/sys/class/net/%s/brforward", bridge);
	f = fopen(path, "rb");
	if (f == NULL) {
		return;
	}
	while (fread(&e, sizeof(e), 1, f) == 1) {
		if (e.is_local) {
			continue;
		}
		if (count == cap) {
			size_t ncap = cap == 0 ? 64 : cap * 2;
			struct fdb_entry *ne = realloc(entries, ncap * sizeof(*entries));

			if (ne == NULL) {
				break;
			}
			entries = ne;
			cap = ncap;
		}
		entries[count++] = e;
	}
	fclose(f);

	if (count == 0) {
		free(entries);
		return;
	}

	port_count = load_bridge_ports(a, bridge, lk, ports, MAX_BRIDGE_PORTS);

	/* Pass 1: find the uplink port (gateway MAC) and shared ports (other apmond nodes) */
	for (i = 0; i < count; i++) {
		unsigned int port_no = ((unsigned int)entries[i].port_hi << 8) | entries[i].port_no;
		struct bridge_port_info *p = find_bridge_port(ports, port_count, port_no);
		char mac[18];

		if (p == NULL) {
			continue;
		}
		apmon_mac_format(entries[i].mac, mac);
		if (is_gw_mac_on_bridge(gw, bridge, mac)) {
			p->is_uplink = 1;
			found_uplink = 1;
		}
		if (!mac_set_has(local_macs, mac) &&
		    (apmond_collector_is_node_mac(mac) || mac_set_has(&gw->peer_node_macs, mac))) {
			p->is_shared = 1;
		}
	}

	/*
	 * If no gateway was found at all, keep today's behaviour for the option device bridge
	 * and be conservative on other bridges. Likewise, if a non-default bridge carries a
	 * default route whose gateway MAC has not resolved to a port yet, wait rather than
	 * claiming the upstream LAN. Explicit wired_port entries still apply.
	 */
	conservative = !is_default_bridge && (!gw->has_any_gateway || (has_gw_route && !found_uplink));
	emitted.count = 0;

	/* Pass 2: emit wired clients learned on physical client ports */
	for (i = 0; i < count; i++) {
		unsigned int port_no = ((unsigned int)entries[i].port_hi << 8) | entries[i].port_no;
		struct bridge_port_info *p = find_bridge_port(ports, port_count, port_no);
		char mac[18];
		int speed;
		int64_t age_ms = (int64_t)entries[i].ageing_timer_value * 10;

		if (p == NULL) {
			continue;
		}
		apmon_mac_format(entries[i].mac, mac);
		if (is_wifi_mac_or_if(macs, mac, p->name)) {
			continue;
		}
		if (mac_set_has(local_macs, mac) || mac_set_has(&emitted, mac)) {
			continue;
		}
		if (p->forced_ignore) {
			continue;
		}
		if (!p->forced_include) {
			if (conservative || p->is_uplink || !p->is_wired) {
				continue;
			}
		}

		mac_set_add(&emitted, mac);
		apmon_json_open_object(clients, NULL);
		apmon_json_string(clients, "client_mac", mac);
		apmon_json_string(clients, "kind", "wired");
		apmon_json_string(clients, "bridge", bridge);
		apmon_json_string(clients, "port", p->name);
		apmon_json_bool(clients, "shared", p->is_shared);
		json_vlan(clients, apmond_port_vlan(p->name, now_ms));
		json_vxlan(clients, p->name, now_ms);

		speed = link_speed(p->name, now_ms);
		if (speed > 0) {
			apmon_json_int(clients, "speed_mbps", speed);
		} else {
			apmon_json_null(clients, "speed_mbps");
		}

		apmon_json_int(clients, "last_seen", (int64_t)now_ms - age_ms);
		apmon_json_close_object(clients);
	}

	free(entries);
}

static void add_wired(struct apmond *a, struct apmon_json *clients, uint64_t now_ms,
		      struct wifi_macs *macs, const struct mac_set *local_macs)
{
	char default_bridge[32];
	char *dot;
	struct link_kinds lk;
	struct gw_info gw;
	DIR *d;
	struct dirent *de;

	/* br-lan.10 (VLAN subinterface on a vlan_filtering bridge) -> br-lan */
	snprintf(default_bridge, sizeof(default_bridge), "%s", a->cfg.device);
	dot = strchr(default_bridge, '.');
	if (dot != NULL) {
		*dot = '\0';
	}

	rtnetlink_link_kinds(&lk);
	collect_gateways_and_peers(a, &gw);

	d = opendir("/sys/class/net");
	if (d == NULL) {
		return;
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') {
			continue;
		}
		if (!is_bridge_dev(de->d_name)) {
			continue;
		}
		scan_bridge_wired(a, de->d_name, default_bridge, &lk, &gw, local_macs, macs, clients, now_ms);
	}
	closedir(d);
}


/* ---------- report ---------- */

char *apmond_build_report(struct apmond *a, uint64_t now_ms)
{
	struct apmon_json j;
	struct apmon_json clients;
	struct wifi_macs *macs = calloc(1, sizeof(*macs));
	struct mac_set local_macs;
	int i;
	if (macs == NULL) {
		return NULL;
	}

	collect_local_macs(a, &local_macs);

	apmon_json_init(&j);
	apmon_json_init(&clients);

	apmon_json_open_object(&j, NULL);
	apmon_json_int(&j, "v", 2);
	apmon_json_string(&j, "type", "report");
	apmon_json_int(&j, "report_time", (int64_t)now_ms);
	apmon_json_int(&j, "interval", a->cfg.interval);
	add_node(a, &j);

	apmon_json_open_array(&j, "node_macs");
	for (i = 0; i < local_macs.count; i++) {
		apmon_json_string(&j, NULL, local_macs.mac[i]);
	}
	apmon_json_close_array(&j);

	/* clients are written into their own buffer, then spliced in as an array */
	apmon_json_open_array(&clients, NULL);
	add_wifi(a, &j, &clients, now_ms, macs);
	add_wired(a, &clients, now_ms, macs, &local_macs);
	apmon_json_close_array(&clients);

	if (clients.failed) {
		j.failed = 1;
	} else {
		apmon_json_raw(&j, "clients", clients.buf);
	}

	apmond_blocks_json(&j);
	apmon_json_close_object(&j);

	apmon_json_free(&clients);
	free(macs);

	if (j.failed) {
		apmon_json_free(&j);
		return NULL;
	}
	return j.buf;
}

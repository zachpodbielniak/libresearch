/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-ip-filter.c - address classification for the SSRF guard and proxies */

#include "net/lrs-ip-filter.h"

#include <string.h>

/*
 * Ranges that must never be reachable through the image proxy or the
 * fetch endpoint: loopback, private, link-local, CGNAT, "this network",
 * benchmarking, documentation, multicast and reserved space, plus the
 * IPv6 equivalents. IPv4-mapped (::ffff:a.b.c.d), IPv4-compatible and
 * NAT64 (64:ff9b::/96) IPv6 addresses are checked by their embedded IPv4
 * address so a v6 spelling cannot smuggle a private v4 target.
 */
static const gchar * const blocked_v4[] = {
	"0.0.0.0/8", "10.0.0.0/8", "100.64.0.0/10", "127.0.0.0/8",
	"169.254.0.0/16", "172.16.0.0/12", "192.0.0.0/24", "192.0.2.0/24",
	"192.88.99.0/24", "192.168.0.0/16", "198.18.0.0/15", "198.51.100.0/24",
	"203.0.113.0/24", "224.0.0.0/4", "240.0.0.0/4", "255.255.255.255/32",
	NULL
};

static const gchar * const blocked_v6[] = {
	"::/128", "::1/128", "100::/64", "2001:db8::/32", "2001::/23",
	"fc00::/7", "fe80::/10", "fec0::/10", "ff00::/8",
	NULL
};

/* Returns the IPv4 address embedded in a mapped/compatible/NAT64 IPv6
 * address, or NULL. */
static GInetAddress *
embedded_v4(
	GInetAddress  *address
){
	const guint8 *b;
	guint i;
	gboolean zeros;

	if (g_inet_address_get_family(address) != G_SOCKET_FAMILY_IPV6)
		return NULL;
	b = g_inet_address_to_bytes(address);

	/* ::ffff:a.b.c.d */
	zeros = TRUE;
	for (i = 0; i < 10; i++)
		zeros = zeros && b[i] == 0;
	if (zeros && b[10] == 0xff && b[11] == 0xff)
		return g_inet_address_new_from_bytes(b + 12, G_SOCKET_FAMILY_IPV4);
	/* ::a.b.c.d (deprecated compatible form), excluding :: and ::1 */
	if (zeros && b[10] == 0 && b[11] == 0 && !(b[12] == 0 && b[13] == 0 && b[14] == 0 && b[15] <= 1))
		return g_inet_address_new_from_bytes(b + 12, G_SOCKET_FAMILY_IPV4);
	/* 64:ff9b::a.b.c.d (NAT64 well-known prefix) */
	if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b) {
		zeros = TRUE;
		for (i = 4; i < 12; i++)
			zeros = zeros && b[i] == 0;
		if (zeros)
			return g_inet_address_new_from_bytes(b + 12, G_SOCKET_FAMILY_IPV4);
	}
	return NULL;
}

static gboolean
matches_any(
	GInetAddress         *address,
	const gchar * const  *cidrs
){
	guint i;

	for (i = 0; cidrs[i] != NULL; i++) {
		g_autoptr(GInetAddressMask) mask = g_inet_address_mask_new_from_string(cidrs[i], NULL);

		if (mask != NULL &&
		    g_inet_address_mask_get_family(mask) == g_inet_address_get_family(address) &&
		    g_inet_address_mask_matches(mask, address))
			return TRUE;
	}
	return FALSE;
}

/**
 * lrs_ip_is_public:
 * @address: an address
 *
 * Returns: %TRUE if @address is globally routable unicast space that the
 *   SSRF guard may connect to
 */
gboolean
lrs_ip_is_public(
	GInetAddress  *address
){
	g_autoptr(GInetAddress) v4 = NULL;

	g_return_val_if_fail(G_IS_INET_ADDRESS(address), FALSE);

	v4 = embedded_v4(address);
	if (v4 != NULL)
		return !matches_any(v4, blocked_v4);
	if (g_inet_address_get_family(address) == G_SOCKET_FAMILY_IPV4)
		return !matches_any(address, blocked_v4);
	return !matches_any(address, blocked_v6);
}

/**
 * lrs_ip_string_is_public:
 * @address: a textual IP address
 *
 * Returns: %TRUE if @address parses and is public; %FALSE otherwise
 */
gboolean
lrs_ip_string_is_public(
	const gchar  *address
){
	g_autoptr(GInetAddress) parsed = NULL;

	if (address == NULL)
		return FALSE;
	parsed = g_inet_address_new_from_string(address);
	return parsed != NULL && lrs_ip_is_public(parsed);
}

/**
 * lrs_host_is_local:
 * @host: (nullable): a URL host: a name, an IPv4 address or an IPv6
 *   address with or without brackets
 *
 * Whether @host names this machine or the local network by its spelling
 * alone, without a DNS lookup: a non-public address literal, "localhost"
 * and *.localhost, a single-label name, or a name under .local, .lan,
 * .internal, .localdomain or .home.arpa. A public instance's name that
 * happens to resolve to a private address is not local by this test.
 *
 * Returns: %TRUE if @host is local by its spelling; %FALSE for %NULL
 */
gboolean
lrs_host_is_local(
	const gchar  *host
){
	static const gchar * const suffixes[] = {
		".localhost", ".local", ".lan", ".internal", ".localdomain", ".home.arpa", NULL
	};
	g_autofree gchar *name = NULL;
	gsize len;
	guint i;

	if (host == NULL || host[0] == '\0')
		return FALSE;

	/* an address literal: [v6], v6 or v4 */
	len = strlen(host);
	if (host[0] == '[' && len > 2 && host[len - 1] == ']')
		name = g_strndup(host + 1, len - 2);
	else
		name = g_ascii_strdown(host, -1);
	if (g_hostname_is_ip_address(name))
		return !lrs_ip_string_is_public(name);

	/* a name: drop a trailing root dot, then look at its shape */
	len = strlen(name);
	if (len > 0 && name[len - 1] == '.')
		name[len - 1] = '\0';
	if (name[0] == '\0' || strchr(name, '.') == NULL)
		return TRUE;
	for (i = 0; suffixes[i] != NULL; i++) {
		if (g_str_has_suffix(name, suffixes[i]))
			return TRUE;
	}
	return FALSE;
}

/**
 * lrs_ip_in_cidrs:
 * @address: an address
 * @cidrs: (array zero-terminated=1): CIDR strings; a bare address means /32 or /128
 *
 * IPv4-mapped IPv6 addresses also match IPv4 entries.
 *
 * Returns: %TRUE if @address lies in any listed range
 */
gboolean
lrs_ip_in_cidrs(
	GInetAddress         *address,
	const gchar * const  *cidrs
){
	g_autoptr(GInetAddress) v4 = NULL;

	g_return_val_if_fail(G_IS_INET_ADDRESS(address), FALSE);
	if (cidrs == NULL)
		return FALSE;
	if (matches_any(address, cidrs))
		return TRUE;
	v4 = embedded_v4(address);
	return v4 != NULL && matches_any(v4, cidrs);
}

/**
 * lrs_ip_resolve_client:
 * @peer: the TCP peer address
 * @forwarded_for: (nullable): the X-Forwarded-For header
 * @trusted_proxies: (nullable) (array zero-terminated=1): trusted CIDRs
 *
 * Determines the client address used for rate limiting. X-Forwarded-For
 * is only honoured when the peer is a trusted proxy; the header is then
 * walked from the right, skipping further trusted hops, and the first
 * untrusted address is the client. Malformed entries stop the walk and
 * the last trusted address is used, so a client cannot spoof its key by
 * injecting garbage.
 *
 * Returns: (transfer full): the client address
 */
gchar *
lrs_ip_resolve_client(
	const gchar          *peer,
	const gchar          *forwarded_for,
	const gchar * const  *trusted_proxies
){
	g_autoptr(GInetAddress) peer_addr = NULL;
	g_auto(GStrv) hops = NULL;
	gchar *client;
	gint i;

	g_return_val_if_fail(peer != NULL, NULL);

	peer_addr = g_inet_address_new_from_string(peer);
	if (peer_addr == NULL || forwarded_for == NULL || forwarded_for[0] == '\0' ||
	    !lrs_ip_in_cidrs(peer_addr, trusted_proxies))
		return g_strdup(peer);

	client = g_strdup(peer);
	hops = g_strsplit(forwarded_for, ",", -1);
	for (i = (gint)g_strv_length(hops) - 1; i >= 0; i--) {
		g_autoptr(GInetAddress) hop = NULL;
		gchar *candidate = g_strstrip(hops[i]);

		hop = g_inet_address_new_from_string(candidate);
		if (hop == NULL)
			break;
		g_free(client);
		client = g_inet_address_to_string(hop);
		if (!lrs_ip_in_cidrs(hop, trusted_proxies))
			break;
	}
	return client;
}

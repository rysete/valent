// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Andy Holmes <andrew.g.r.holmes@gmail.com>

#define G_LOG_DOMAIN "valent-p2p-plugin"

#include "config.h"

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <valent.h>

#include "valent-p2p-plugin.h"

/* ── wpa_supplicant D-Bus constants ───────────────────────────────────────── */
#define WPA_BUS_NAME     "fi.w1.wpa_supplicant1"
#define WPA_OBJECT_PATH  "/fi/w1/wpa_supplicant1"
#define WPA_INTERFACE    "fi.w1.wpa_supplicant1"
#define WPA_P2PDEV_IFACE "fi.w1.wpa_supplicant1.Interface.P2PDevice"
#define WPA_IFACE_IFACE  "fi.w1.wpa_supplicant1.Interface"

/* Fixed GO IP — matches Android WFD convention for out-of-the-box peer compat */
#define VALENT_P2P_GO_IP   "192.168.49.1"
#define VALENT_P2P_GO_CIDR "192.168.49.1/24"

/* Default KDE Connect LAN port advertised to the peer when we are GO.
 * TODO: read from ValentLanChannelService once an accessor is available. */
#define VALENT_LAN_DEFAULT_PORT 1716

struct _ValentP2PPlugin
{
  ValentDevicePlugin parent_instance;

  /* ── Client state (connecting to peer's group) ──────────────────────── */
  char              *p2p_ip;
  char              *p2p_ssid;
  uint16_t           p2p_port;
  gboolean           link_active;
  gboolean           link_requested;
  guint              find_retry_id;   /* periodic StartFind re-trigger */

  /* ── Group Owner state (Valent hosts the group) ─────────────────────── */
  gboolean           is_go;
  gboolean           go_pending;      /* GroupAdd called, waiting for signal */
  gboolean           go_send_request; /* TRUE → send p2p.request{action:"go"}
                                         FALSE → send p2p.response{status:"go"} */
  char              *go_wpa_iface;    /* wpa_supplicant interface D-Bus path  */
  char              *go_group_iface;  /* wpa_supplicant group iface D-Bus path */
  char              *go_linux_iface;  /* Linux network interface name          */
  guint              go_group_signal; /* P2PGroupStarted subscription id       */
  GDBusConnection   *wpa_bus;         /* held system-bus ref for signal lifetime */
};

G_DEFINE_FINAL_TYPE (ValentP2PPlugin, valent_p2p_plugin, VALENT_TYPE_DEVICE_PLUGIN)

typedef enum {
  PROP_ACTIVE = 1,
  PROP_HOST,
  PROP_PORT,
} ValentP2PPluginProperty;

static GParamSpec *properties[PROP_PORT + 1] = { NULL, };

/* ── Forward declarations ─────────────────────────────────────────────────── */
static void valent_p2p_start_go     (ValentP2PPlugin *self,
                                     gboolean         send_request);
static void valent_p2p_stop_go      (ValentP2PPlugin *self);
static void handle_p2p_response     (ValentP2PPlugin *self,
                                     JsonNode        *packet);

/* ═══════════════════════════════════════════════════════════════════════════
 * Client-side helpers (connect to peer's group)
 * ═══════════════════════════════════════════════════════════════════════════ */

static void
on_nmcli_connect_done (GObject      *source,
                       GAsyncResult *result,
                       gpointer      user_data)
{
  g_autoptr (GError) error = NULL;

  if (!g_subprocess_wait_check_finish (G_SUBPROCESS (source), result, &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("nmcli connect failed: %s", error->message);
      return;
    }

  /* Connection established — tell the device manager to re-discover peers */
  ValentDeviceManager *manager = valent_device_manager_get_default ();
  if (manager != NULL)
    valent_device_manager_refresh (manager);
}

static void
valent_p2p_connect_ap (const char *ssid,
                       const char *passphrase)
{
  g_autoptr (GSubprocess) proc = NULL;
  g_autoptr (GError) error = NULL;
  /* 1. Remove any stale profile for this SSID (avoids "profile exists" errors).
   * 2. Connect and set the profile as non-default and non-autoconnect so it
   *    never hijacks routing or reconnects spontaneously. */
  const char *argv[] = {
    "bash", "-c",
    "cur=$(nmcli -t -f TYPE,STATE,CONNECTION dev 2>/dev/null | grep '^wifi:connected:' | cut -d: -f3); "
    "if [ -n \"$cur\" ] && [[ \"$cur\" != DIRECT-* ]]; then "
    "  echo \"Wi-Fi already connected to '$cur'; preserving station and skipping P2P association.\"; "
    "  exit 0; "
    "fi; "
    "nmcli connection delete \"$0\" 2>/dev/null || true; "
    "nmcli dev wifi connect \"$0\" password \"$1\" && "
    "nmcli connection modify \"$0\" "
    "  ipv4.never-default yes ipv6.never-default yes "
    "  connection.autoconnect no 2>/dev/null || true",
    ssid, passphrase, NULL
  };

  g_message ("Connecting to Wi-Fi Direct SSID \"%s\"...", ssid);
  proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_NONE, &error);
  if (proc == NULL)
    {
      g_warning ("Failed to spawn nmcli connect: %s", error->message);
      return;
    }

  /* Wait for nmcli to finish; only refresh on success — no blind timeouts. */
  g_subprocess_wait_check_async (proc, NULL, on_nmcli_connect_done, NULL);
}

static void
valent_p2p_disconnect_ap (const char *ssid)
{
  g_autoptr (GSubprocess) proc = NULL;
  g_autoptr (GError) error = NULL;
  /* Bring the connection down and delete its profile so it doesn't accumulate
   * across sessions; errors are ignored since the profile may not exist. */
  const char *argv[] = {
    "bash", "-c",
    "nmcli connection down \"$0\" 2>/dev/null; "
    "nmcli connection delete \"$0\" 2>/dev/null; true",
    ssid, NULL
  };

  proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_NONE, &error);
  if (proc == NULL)
    g_warning ("Failed to spawn nmcli disconnect: %s", error->message);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Endpoint state management
 * ═══════════════════════════════════════════════════════════════════════════ */

static void
valent_p2p_plugin_clear_endpoint (ValentP2PPlugin *self)
{
  g_assert (VALENT_IS_P2P_PLUGIN (self));

  /* Stop the periodic scan retry — we're tearing down, not waiting for a link */
  g_clear_handle_id (&self->find_retry_id, g_source_remove);

  /* Tear down the P2P group if Valent was the Group Owner */
  valent_p2p_stop_go (self);

  if (self->p2p_ssid != NULL)
    {
      valent_p2p_disconnect_ap (self->p2p_ssid);
      g_clear_pointer (&self->p2p_ssid, g_free);
    }

  if (self->link_active)
    {
      self->link_active = FALSE;
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_ACTIVE]);
    }

  if (self->p2p_ip != NULL)
    {
      g_clear_pointer (&self->p2p_ip, g_free);
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_HOST]);
    }

  if (self->p2p_port != 0)
    {
      self->p2p_port = 0;
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_PORT]);
    }
}

static void
valent_p2p_plugin_set_endpoint (ValentP2PPlugin *self,
                                const char      *host,
                                uint16_t         port)
{
  g_assert (VALENT_IS_P2P_PLUGIN (self));
  g_assert (host != NULL);

  if (g_set_str (&self->p2p_ip, host))
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_HOST]);

  if (self->p2p_port != port)
    {
      self->p2p_port = port;
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_PORT]);
    }

  if (!self->link_active)
    {
      self->link_active = TRUE;
      /* Link is up — stop the periodic scan retry */
      g_clear_handle_id (&self->find_retry_id, g_source_remove);
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_ACTIVE]);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Group Owner (GO) support
 *
 * When the peer sends {action:"start"} but cannot provide credentials, or
 * when we receive {status:"ready"} (peer also can't be GO), Valent creates
 * a Wi-Fi Direct group via wpa_supplicant's P2PDevice D-Bus interface:
 *
 *   1. valent_p2p_start_go() → P2PDevice.GroupAdd (autonomous GO, 5 GHz)
 *   2. on_p2p_group_started() signal → read SSID/passphrase/ifname
 *   3. Configure p2p-wlan0-N with NM shared mode (static IP + built-in DHCP)
 *   4. Send credentials to peer:
 *        - If responding to peer's "start": p2p.response{status:"go", ...}
 *        - If peer sent "ready" first:      p2p.request{action:"go", ...}
 *   5. Peer receives creds → connects as client → link_active = TRUE on peer
 *
 * New protocol fields (all backward-compatible):
 *   p2p.response  { status:"go", ip, port, ssid, passphrase }
 *   p2p.request   { action:"go", ip, port, ssid, passphrase }
 * ═══════════════════════════════════════════════════════════════════════════ */

static void
valent_p2p_stop_go (ValentP2PPlugin *self)
{
  if (!self->is_go && !self->go_pending)
    return;

  /* Unsubscribe from P2PGroupStarted while the bus connection is still valid */
  if (self->go_group_signal != 0 && self->wpa_bus != NULL)
    {
      g_dbus_connection_signal_unsubscribe (self->wpa_bus, self->go_group_signal);
      self->go_group_signal = 0;
    }

  /* Bring down the NM connection that managed DHCP on the group interface */
  if (self->go_linux_iface != NULL)
    {
      g_autoptr (GError) error = NULL;
      const char *argv[] = {
        "bash", "-c",
        "nmcli connection down valent-p2p-go 2>/dev/null; "
        "nmcli connection delete valent-p2p-go 2>/dev/null; true",
        NULL
      };
      g_autoptr (GSubprocess) proc = g_subprocess_newv (argv,
                                                         G_SUBPROCESS_FLAGS_NONE,
                                                         &error);
      if (proc == NULL)
        g_warning ("%s(): nmcli cleanup: %s", G_STRFUNC, error->message);
    }

  /* Tell wpa_supplicant to remove the P2P group */
  if (self->wpa_bus != NULL && self->go_wpa_iface != NULL &&
      self->go_group_iface != NULL)
    {
      g_dbus_connection_call (self->wpa_bus,
                              WPA_BUS_NAME,
                              self->go_wpa_iface,
                              WPA_P2PDEV_IFACE,
                              "GroupRemove",
                              g_variant_new ("(o)", self->go_group_iface),
                              NULL,
                              G_DBUS_CALL_FLAGS_NONE,
                              2000,
                              NULL, NULL, NULL);
    }

  g_clear_pointer (&self->go_wpa_iface, g_free);
  g_clear_pointer (&self->go_group_iface, g_free);
  g_clear_pointer (&self->go_linux_iface, g_free);
  g_clear_object (&self->wpa_bus);
  self->is_go = FALSE;
  self->go_pending = FALSE;
  self->go_send_request = FALSE;
}

/* Called by wpa_supplicant when our P2P group has started and we are GO.
 * Reads SSID, passphrase, and group interface name from the signal dict,
 * configures the interface via NetworkManager (shared mode = built-in DHCP),
 * and sends credentials to the peer via the appropriate packet type. */
static void
on_p2p_group_started (GDBusConnection *bus,
                      const char      *sender_name,
                      const char      *object_path,
                      const char      *interface_name,
                      const char      *signal_name,
                      GVariant        *parameters,
                      gpointer         user_data)
{
  ValentP2PPlugin *self = VALENT_P2P_PLUGIN (user_data);
  g_autoptr (GVariant) props = NULL;
  g_autoptr (GVariant) ssid_v = NULL;
  g_autoptr (GVariant) ifname_res = NULL;
  g_autoptr (GVariant) ifname_inner = NULL;
  g_autoptr (GError) error = NULL;
  const char *group_obj = NULL;
  const char *role = NULL;
  const char *passphrase = NULL;
  const char *ifname = NULL;
  g_autofree char *ssid = NULL;

  g_assert (VALENT_IS_P2P_PLUGIN (self));

  if (!self->go_pending)
    return;

  /* Parameters: (a{sv}) — a tuple holding one property dict */
  g_variant_get (parameters, "(@a{sv})", &props);

  /* Only handle groups where we are the Group Owner */
  if (!g_variant_lookup (props, "role", "&s", &role) ||
      !g_str_equal (role, "GO"))
    return;

  /* Group interface D-Bus object path — required */
  if (!g_variant_lookup (props, "interface_object", "o", &group_obj))
    {
      g_warning ("%s(): P2PGroupStarted missing interface_object", G_STRFUNC);
      return;
    }

  /* SSID is a raw byte array ("ay"), not a null-terminated string */
  ssid_v = g_variant_lookup_value (props, "SSID", G_VARIANT_TYPE ("ay"));
  if (ssid_v != NULL)
    {
      gsize len = 0;
      const guchar *bytes = g_variant_get_fixed_array (ssid_v, &len, sizeof (guchar));
      ssid = g_strndup ((const char *) bytes, len);
    }

  g_variant_lookup (props, "passphrase", "&s", &passphrase);

  if (ssid == NULL || passphrase == NULL || *ssid == '\0' || *passphrase == '\0')
    {
      g_warning ("%s(): P2PGroupStarted missing SSID or passphrase", G_STRFUNC);
      return;
    }

  /* Resolve the Linux interface name (e.g. "p2p-wlan0-0") from the wpa object */
  ifname_res = g_dbus_connection_call_sync (bus,
                                             WPA_BUS_NAME,
                                             group_obj,
                                             "org.freedesktop.DBus.Properties",
                                             "Get",
                                             g_variant_new ("(ss)",
                                                            WPA_IFACE_IFACE,
                                                            "Ifname"),
                                             G_VARIANT_TYPE ("(v)"),
                                             G_DBUS_CALL_FLAGS_NONE,
                                             2000, NULL, &error);
  if (ifname_res == NULL)
    {
      g_warning ("%s(): failed to get group ifname: %s", G_STRFUNC, error->message);
      return;
    }

  g_variant_get (ifname_res, "(v)", &ifname_inner);
  ifname = g_variant_get_string (ifname_inner, NULL);

  /* Persist group state */
  g_set_str (&self->go_group_iface, group_obj);
  g_set_str (&self->go_linux_iface, ifname);
  self->go_pending = FALSE;
  self->is_go = TRUE;

  g_message ("%s(): Wi-Fi Direct GO ready — SSID=%s iface=%s",
             G_STRFUNC, ssid, ifname);

  /* Configure the group interface:
   *   • ipv4.method shared  →  NM assigns 192.168.49.1 and starts dnsmasq
   *   • connection.autoconnect no  →  never reconnects on its own
   * Falls back to a manual 'ip addr add' if NM refuses the interface type. */
  const char *nm_argv[] = {
    "bash", "-c",
    "nmcli connection delete valent-p2p-go 2>/dev/null || true; "
    "nmcli connection add type ethernet ifname \"$0\" con-name valent-p2p-go "
    "  ipv4.method shared "
    "  ipv4.addresses " VALENT_P2P_GO_CIDR " "
    "  connection.autoconnect no && "
    "nmcli connection up valent-p2p-go ifname \"$0\" || "
    /* Fallback: bare IP assignment without DHCP (Valent-to-Valent still works) */
    "(ip link set \"$0\" up && "
    " ip addr flush dev \"$0\" && "
    " ip addr add " VALENT_P2P_GO_CIDR " dev \"$0\")",
    ifname, NULL
  };

  g_autoptr (GSubprocess) nm_proc = g_subprocess_newv (nm_argv,
                                                        G_SUBPROCESS_FLAGS_NONE,
                                                        &error);
  if (nm_proc == NULL)
    g_warning ("%s(): failed to configure GO interface: %s", G_STRFUNC, error->message);

  /* Mark link as active from the GO side as well */
  valent_p2p_plugin_set_endpoint (self, VALENT_P2P_GO_IP, VALENT_LAN_DEFAULT_PORT);

  /* Send credentials to the peer.
   *
   * go_send_request == FALSE: respond to the peer's "start" request
   * go_send_request == TRUE:  peer sent "ready" first; inform it via "go" action
   */
  g_autoptr (JsonBuilder) builder = NULL;
  g_autoptr (JsonNode) packet = NULL;

  if (self->go_send_request)
    {
      valent_packet_init (&builder, "kdeconnect.p2p.request");
      json_builder_set_member_name (builder, "action");
      json_builder_add_string_value (builder, "go");
    }
  else
    {
      valent_packet_init (&builder, "kdeconnect.p2p.response");
      json_builder_set_member_name (builder, "status");
      json_builder_add_string_value (builder, "go");
    }

  json_builder_set_member_name (builder, "ssid");
  json_builder_add_string_value (builder, ssid);
  json_builder_set_member_name (builder, "passphrase");
  json_builder_add_string_value (builder, passphrase);
  json_builder_set_member_name (builder, "ip");
  json_builder_add_string_value (builder, VALENT_P2P_GO_IP);
  json_builder_set_member_name (builder, "port");
  json_builder_add_int_value (builder, VALENT_LAN_DEFAULT_PORT);
  packet = valent_packet_end (&builder);

  valent_device_plugin_queue_packet (VALENT_DEVICE_PLUGIN (self), packet);
}

/* Ask wpa_supplicant to create an autonomous P2P group (Valent becomes GO).
 *
 * @send_request: if TRUE, credentials are later sent as a p2p.request
 *                {action:"go"}; if FALSE, as a p2p.response{status:"go"}.
 *
 * The actual group creation is async — on_p2p_group_started() is called
 * when wpa_supplicant finishes. If wpa_supplicant is unavailable the
 * function returns silently (go_pending stays FALSE) so the caller can
 * fall back to sending a "ready" response. */
static void
valent_p2p_start_go (ValentP2PPlugin *self,
                     gboolean         send_request)
{
  g_autoptr (GVariant) iface_res = NULL;
  g_autoptr (GError) error = NULL;
  const char *iface_path = NULL;
  GVariantBuilder args;

  g_assert (VALENT_IS_P2P_PLUGIN (self));

  if (self->go_pending || self->is_go)
    return;

  /* Acquire (or reuse) a ref-counted system bus connection.
   * The system bus is a process-level singleton in GLib so the ref is cheap. */
  if (self->wpa_bus == NULL)
    {
      self->wpa_bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
      if (self->wpa_bus == NULL)
        {
          g_debug ("%s(): system bus unavailable: %s", G_STRFUNC, error->message);
          return;
        }
    }

  /* Resolve wpa_supplicant interface path for the primary wireless device */
  iface_res = g_dbus_connection_call_sync (self->wpa_bus,
                                            WPA_BUS_NAME,
                                            WPA_OBJECT_PATH,
                                            WPA_INTERFACE,
                                            "GetInterface",
                                            g_variant_new ("(s)", "wlan0"),
                                            G_VARIANT_TYPE ("(o)"),
                                            G_DBUS_CALL_FLAGS_NONE,
                                            2000, NULL, &error);
  if (iface_res == NULL)
    {
      /* wpa_supplicant not running or no wlan0 — fall back gracefully */
      g_debug ("%s(): wpa_supplicant unavailable: %s", G_STRFUNC, error->message);
      return;
    }

  g_variant_get (iface_res, "(&o)", &iface_path);
  g_set_str (&self->go_wpa_iface, iface_path);
  self->go_send_request = send_request;

  /* Subscribe to P2PGroupStarted *before* calling GroupAdd so we never miss
   * the signal if wpa_supplicant is very fast. */
  self->go_group_signal = g_dbus_connection_signal_subscribe (
      self->wpa_bus,
      WPA_BUS_NAME,
      WPA_P2PDEV_IFACE,
      "P2PGroupStarted",
      iface_path,
      NULL,
      G_DBUS_SIGNAL_FLAGS_NONE,
      on_p2p_group_started,
      g_object_ref (self),
      g_object_unref);

  /* P2PDevice.GroupAdd — autonomous GO (no peer negotiation), prefer 5 GHz */
  g_variant_builder_init (&args, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&args, "{sv}", "persistent",
                          g_variant_new_boolean (FALSE));
  g_variant_builder_add (&args, "{sv}", "freq",
                          g_variant_new_int32 (5180));  /* 5 GHz, ch 36 */

  g_dbus_connection_call (self->wpa_bus,
                           WPA_BUS_NAME,
                           iface_path,
                           WPA_P2PDEV_IFACE,
                           "GroupAdd",
                           g_variant_new ("(a{sv})", &args),
                           NULL,
                           G_DBUS_CALL_FLAGS_NONE,
                           10000,
                           NULL,
                           NULL,   /* response handled via P2PGroupStarted signal */
                           NULL);

  self->go_pending = TRUE;
  g_message ("%s(): creating Wi-Fi Direct group on %s (5 GHz preferred)…",
             G_STRFUNC, iface_path);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Packet handlers
 * ═══════════════════════════════════════════════════════════════════════════ */

/* Called for both kdeconnect.p2p.response and for the "go" action in
 * kdeconnect.p2p.request (which carries the same credential fields). */
static void
handle_p2p_response (ValentP2PPlugin *self,
                     JsonNode        *packet)
{
  const char *ip = NULL;
  const char *ssid = NULL;
  const char *passphrase = NULL;
  int64_t port = 0;

  g_assert (VALENT_IS_P2P_PLUGIN (self));

  if (!valent_packet_get_string (packet, "ip", &ip))
    {
      const char *status = NULL;

      /* Peer is not the GO either — try to take the GO role ourselves.
       * When the group is ready, on_p2p_group_started() will send a
       * p2p.request{action:"go"} with our credentials. */
      if (valent_packet_get_string (packet, "status", &status) &&
          g_str_equal (status, "ready"))
        {
          g_debug ("%s(): peer sent ready — attempting to become GO", G_STRFUNC);
          valent_p2p_start_go (self, TRUE /* send p2p.request when ready */);
        }

      return;
    }

  if (valent_packet_get_int (packet, "port", &port) &&
      (port < 0 || port > G_MAXUINT16))
    {
      g_debug ("%s(): expected \"port\" field holding a uint16", G_STRFUNC);
      return;
    }

  valent_p2p_plugin_set_endpoint (self, ip, (uint16_t) port);

  valent_packet_get_string (packet, "ssid", &ssid);
  valent_packet_get_string (packet, "passphrase", &passphrase);

  g_message ("%s(): Wi-Fi Direct P2P link ready: IP=%s, SSID=%s",
             G_STRFUNC,
             self->p2p_ip,
             ssid ? ssid : "unknown");

  if (ssid != NULL && passphrase != NULL && *ssid != '\0' && *passphrase != '\0')
    {
      if (g_strcmp0 (self->p2p_ssid, ssid) != 0)
        {
          g_set_str (&self->p2p_ssid, ssid);
          valent_p2p_connect_ap (ssid, passphrase);
        }
    }
}

static void
handle_p2p_request (ValentP2PPlugin *self,
                    JsonNode        *packet)
{
  const char *action = NULL;

  g_assert (VALENT_IS_P2P_PLUGIN (self));

  if (!valent_packet_get_string (packet, "action", &action))
    return;

  /* Peer is telling us to stop the link */
  if (g_str_equal (action, "stop"))
    {
      valent_p2p_plugin_clear_endpoint (self);
      return;
    }

  /* Peer became GO after we sent "ready" and is now advertising credentials.
   * The "go" action carries the same ip/port/ssid/passphrase fields as a
   * normal p2p.response so we can reuse handle_p2p_response(). */
  if (g_str_equal (action, "go"))
    {
      handle_p2p_response (self, packet);
      return;
    }

  /* action == "start": peer wants a P2P link — try to become GO ourselves.
   * on_p2p_group_started() will send p2p.response{status:"go"} asynchronously.
   * If wpa_supplicant is unavailable (go_pending stays FALSE), fall back to
   * the legacy "ready" response so backward-compatible peers can be GO. */
  valent_p2p_start_go (self, FALSE /* send p2p.response when ready */);

  if (!self->go_pending && !self->is_go)
    {
      g_autoptr (JsonBuilder) builder = NULL;
      g_autoptr (JsonNode) response = NULL;

      g_debug ("%s(): cannot be GO — sending ready fallback", G_STRFUNC);
      valent_packet_init (&builder, "kdeconnect.p2p.response");
      json_builder_set_member_name (builder, "status");
      json_builder_add_string_value (builder, "ready");
      response = valent_packet_end (&builder);

      valent_device_plugin_queue_packet (VALENT_DEVICE_PLUGIN (self), response);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * GActions
 * ═══════════════════════════════════════════════════════════════════════════ */

static void
request_link_action (GSimpleAction *action,
                     GVariant      *parameter,
                     gpointer       user_data)
{
  valent_p2p_plugin_request_link (VALENT_P2P_PLUGIN (user_data));
}

static void
release_link_action (GSimpleAction *action,
                     GVariant      *parameter,
                     gpointer       user_data)
{
  valent_p2p_plugin_release_link (VALENT_P2P_PLUGIN (user_data));
}

static const GActionEntry actions[] = {
    {"request-link", request_link_action, NULL, NULL, NULL},
    {"release-link", release_link_action, NULL, NULL, NULL},
};

/* ═══════════════════════════════════════════════════════════════════════════
 * ValentDevicePlugin
 * ═══════════════════════════════════════════════════════════════════════════ */

static void
valent_p2p_plugin_update_state (ValentDevicePlugin *plugin,
                                ValentDeviceState   state)
{
  ValentP2PPlugin *self = VALENT_P2P_PLUGIN (plugin);
  gboolean available;

  g_assert (VALENT_IS_P2P_PLUGIN (self));

  available = (state & VALENT_DEVICE_STATE_CONNECTED) != 0 &&
              (state & VALENT_DEVICE_STATE_PAIRED) != 0;

  valent_extension_toggle_actions (VALENT_EXTENSION (plugin), available);

  if (!available)
    {
      self->link_requested = FALSE;
      valent_p2p_plugin_clear_endpoint (self);
    }
}

static void
valent_p2p_plugin_handle_packet (ValentDevicePlugin *plugin,
                                 const char         *type,
                                 JsonNode           *packet)
{
  ValentP2PPlugin *self = VALENT_P2P_PLUGIN (plugin);

  g_assert (VALENT_IS_P2P_PLUGIN (self));

  if (g_strcmp0 (type, "kdeconnect.p2p.request") == 0)
    handle_p2p_request (self, packet);
  else if (g_strcmp0 (type, "kdeconnect.p2p.response") == 0)
    handle_p2p_response (self, packet);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * NetworkManager Wi-Fi P2P scan trigger + periodic retry
 * ═══════════════════════════════════════════════════════════════════════════ */

static void
valent_p2p_trigger_nm_find (void)
{
  g_autoptr (GDBusConnection) system_bus = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) res = NULL;
  const char *dev_path = NULL;

  system_bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
  if (system_bus == NULL)
    return;

  /* Dynamically query NetworkManager for the p2p-dev-wlan0 device path */
  res = g_dbus_connection_call_sync (system_bus,
                                     "org.freedesktop.NetworkManager",
                                     "/org/freedesktop/NetworkManager",
                                     "org.freedesktop.NetworkManager",
                                     "GetDeviceByIpIface",
                                     g_variant_new ("(s)", "p2p-dev-wlan0"),
                                     G_VARIANT_TYPE ("(o)"),
                                     G_DBUS_CALL_FLAGS_NONE,
                                     1000,
                                     NULL,
                                     NULL);
  if (res == NULL)
    return;

  g_variant_get (res, "(&o)", &dev_path);
  if (dev_path == NULL || *dev_path == '\0')
    return;

  /* Trigger probe scan on the active Wi-Fi P2P device */
  g_dbus_connection_call (system_bus,
                          "org.freedesktop.NetworkManager",
                          dev_path,
                          "org.freedesktop.NetworkManager.Device.WifiP2P",
                          "StartFind",
                          g_variant_new ("(@a{sv})",
                                         g_variant_new_array (G_VARIANT_TYPE ("{sv}"),
                                                              NULL, 0)),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          1000,
                          NULL,
                          NULL,
                          NULL);
}

/* Re-trigger the NM Wi-Fi P2P scan every 90 s while we are waiting for a link.
 * NM's own StartFind has an internal ~2 min timeout, so re-arming before it
 * expires keeps hardware beacons alive without any kernel-side gaps. */
static gboolean
on_p2p_find_retry (gpointer user_data)
{
  ValentP2PPlugin *self = VALENT_P2P_PLUGIN (user_data);

  if (self->link_active)
    {
      self->find_retry_id = 0;
      return G_SOURCE_REMOVE;
    }

  g_debug ("%s(): re-triggering Wi-Fi P2P StartFind scan", G_STRFUNC);
  valent_p2p_trigger_nm_find ();
  return G_SOURCE_CONTINUE;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Public API
 * ═══════════════════════════════════════════════════════════════════════════ */

void
valent_p2p_plugin_request_link (ValentP2PPlugin *self)
{
  g_autoptr (JsonBuilder) builder = NULL;
  g_autoptr (JsonNode) packet = NULL;

  g_return_if_fail (VALENT_IS_P2P_PLUGIN (self));

  /* Trigger local Wi-Fi Direct hardware probe beacon scan */
  valent_p2p_trigger_nm_find ();

  /* Arm a periodic retry so the hardware stays in discovery mode until the
   * peer is found — NM's StartFind window expires after ~2 minutes. */
  if (self->find_retry_id == 0)
    self->find_retry_id = g_timeout_add_seconds (90, on_p2p_find_retry, self);

  valent_packet_init (&builder, "kdeconnect.p2p.request");
  json_builder_set_member_name (builder, "action");
  json_builder_add_string_value (builder, "start");
  packet = valent_packet_end (&builder);

  valent_device_plugin_queue_packet (VALENT_DEVICE_PLUGIN (self), packet);
  self->link_requested = TRUE;
}

void
valent_p2p_plugin_release_link (ValentP2PPlugin *self)
{
  g_autoptr (JsonBuilder) builder = NULL;
  g_autoptr (JsonNode) packet = NULL;

  g_return_if_fail (VALENT_IS_P2P_PLUGIN (self));

  /* Cancel the periodic scan retry before notifying the peer */
  g_clear_handle_id (&self->find_retry_id, g_source_remove);

  valent_packet_init (&builder, "kdeconnect.p2p.request");
  json_builder_set_member_name (builder, "action");
  json_builder_add_string_value (builder, "stop");
  packet = valent_packet_end (&builder);

  valent_device_plugin_queue_packet (VALENT_DEVICE_PLUGIN (self), packet);
  self->link_requested = FALSE;
  valent_p2p_plugin_clear_endpoint (self);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * GObject
 * ═══════════════════════════════════════════════════════════════════════════ */

static void
valent_p2p_plugin_constructed (GObject *object)
{
  ValentDevicePlugin *plugin = VALENT_DEVICE_PLUGIN (object);

  G_OBJECT_CLASS (valent_p2p_plugin_parent_class)->constructed (object);

  g_action_map_add_action_entries (G_ACTION_MAP (plugin),
                                   actions,
                                   G_N_ELEMENTS (actions),
                                   plugin);
}

static void
valent_p2p_plugin_finalize (GObject *object)
{
  ValentP2PPlugin *self = VALENT_P2P_PLUGIN (object);

  g_clear_handle_id (&self->find_retry_id, g_source_remove);

  /* Unsubscribe signal before releasing the bus connection */
  if (self->go_group_signal != 0 && self->wpa_bus != NULL)
    g_dbus_connection_signal_unsubscribe (self->wpa_bus, self->go_group_signal);

  g_clear_pointer (&self->go_wpa_iface, g_free);
  g_clear_pointer (&self->go_group_iface, g_free);
  g_clear_pointer (&self->go_linux_iface, g_free);
  g_clear_object (&self->wpa_bus);
  g_clear_pointer (&self->p2p_ip, g_free);

  G_OBJECT_CLASS (valent_p2p_plugin_parent_class)->finalize (object);
}

static void
valent_p2p_plugin_get_property (GObject    *object,
                                guint       prop_id,
                                GValue     *value,
                                GParamSpec *pspec)
{
  ValentP2PPlugin *self = VALENT_P2P_PLUGIN (object);

  switch ((ValentP2PPluginProperty) prop_id)
    {
    case PROP_ACTIVE:
      g_value_set_boolean (value, valent_p2p_plugin_get_active (self));
      break;

    case PROP_HOST:
      g_value_set_string (value, valent_p2p_plugin_get_host (self));
      break;

    case PROP_PORT:
      g_value_set_uint (value, valent_p2p_plugin_get_port (self));
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
valent_p2p_plugin_class_init (ValentP2PPluginClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  ValentDevicePluginClass *plugin_class = VALENT_DEVICE_PLUGIN_CLASS (klass);

  object_class->constructed = valent_p2p_plugin_constructed;
  object_class->finalize = valent_p2p_plugin_finalize;
  object_class->get_property = valent_p2p_plugin_get_property;

  plugin_class->handle_packet = valent_p2p_plugin_handle_packet;
  plugin_class->update_state = valent_p2p_plugin_update_state;

  properties [PROP_ACTIVE] =
    g_param_spec_boolean ("active", NULL, NULL,
                          FALSE,
                          (G_PARAM_READABLE |
                           G_PARAM_EXPLICIT_NOTIFY |
                           G_PARAM_STATIC_STRINGS));

  properties [PROP_HOST] =
    g_param_spec_string ("host", NULL, NULL,
                         NULL,
                         (G_PARAM_READABLE |
                          G_PARAM_EXPLICIT_NOTIFY |
                          G_PARAM_STATIC_STRINGS));

  properties [PROP_PORT] =
    g_param_spec_uint ("port", NULL, NULL,
                       0, G_MAXUINT16, 0,
                       (G_PARAM_READABLE |
                        G_PARAM_EXPLICIT_NOTIFY |
                        G_PARAM_STATIC_STRINGS));

  g_object_class_install_properties (object_class, G_N_ELEMENTS (properties), properties);
}

static void
valent_p2p_plugin_init (ValentP2PPlugin *self)
{
}

const char *
valent_p2p_plugin_get_host (ValentP2PPlugin *self)
{
  g_return_val_if_fail (VALENT_IS_P2P_PLUGIN (self), NULL);

  return self->p2p_ip;
}

uint16_t
valent_p2p_plugin_get_port (ValentP2PPlugin *self)
{
  g_return_val_if_fail (VALENT_IS_P2P_PLUGIN (self), 0);

  return self->p2p_port;
}

gboolean
valent_p2p_plugin_get_active (ValentP2PPlugin *self)
{
  g_return_val_if_fail (VALENT_IS_P2P_PLUGIN (self), FALSE);

  return self->link_active;
}

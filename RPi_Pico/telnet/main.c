#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "pico/stdio_usb.h"
#include "lwip/tcp.h"
#include "cli_demo_setup.h"
#include "wifi_credentials.h"

#define CLI_TELNET_PORT 2323

/* How often wifi_task() checks the link and advances the WiFi state machine. */
#ifndef CLI_WIFI_TASK_PERIOD_MS
#define CLI_WIFI_TASK_PERIOD_MS 50U
#endif

/* A join attempt still without an address after this long is abandoned and retried; a link
 * that was interrupted and has not recovered after this long gets a fresh join. */
#ifndef CLI_WIFI_JOIN_TIMEOUT_MS
#define CLI_WIFI_JOIN_TIMEOUT_MS 20000U
#endif

/* Pause between a failed join attempt and the next one. */
#ifndef CLI_WIFI_RETRY_DELAY_MS
#define CLI_WIFI_RETRY_DELAY_MS 1000U
#endif

/* Pause before retrying when the telnet listen PCB could not be created. */
#ifndef CLI_SERVER_RETRY_DELAY_MS
#define CLI_SERVER_RETRY_DELAY_MS 1000U
#endif

/* A client that connects while a session runs waits up to this long for the session slot.
 * Meanwhile the session's client is probed: one that has dropped the connection (typically
 * the same user reconnecting after an outage) answers with a reset, the session ends and the
 * waiting client takes over. A session whose client is still there keeps the slot. */
#ifndef CLI_TELNET_PENDING_TIMEOUT_MS
#define CLI_TELNET_PENDING_TIMEOUT_MS 2000U
#endif

/* At boot, wait this long for a USB serial monitor so the first prints are visible. */
#ifndef CLI_USB_WAIT_MS
#define CLI_USB_WAIT_MS 3000U
#endif

/* Set to 1 to log why WiFi join attempts fail: every WiFi event received while not joined,
 * as [ms] ASYNC(flags,EVENT,status,reason,itf), and once joined the access point's channel,
 * signal strength and security. Can also be set from CMake:
 *   target_compile_definitions(OpenLibCLI PRIVATE CLI_WIFI_DIAG=1) */
#ifndef CLI_WIFI_DIAG
#define CLI_WIFI_DIAG 0
#endif

/* WiFi connection states, advanced by wifi_task() without ever blocking. */
typedef enum
{
  WIFI_STATE_START,      /* start a join attempt */
  WIFI_STATE_JOINING,    /* attempt in progress: wait for an address, a failure or the timeout */
  WIFI_STATE_CONNECTED,  /* joined with an address: watch the link */
  WIFI_STATE_REJOINING,  /* link interrupted while joined: wait for it to recover, or rejoin */
  WIFI_STATE_RETRY_WAIT  /* attempt failed: wait CLI_WIFI_RETRY_DELAY_MS, then start again */
} wifi_state_t;

/* Telnet server / CLI session states, advanced by cli_task() without ever blocking. */
typedef enum
{
  CLI_TASK_SERVER_START, /* create the telnet listen PCB */
  CLI_TASK_SERVER_RETRY, /* the listen PCB could not be created: wait, then try again */
  CLI_TASK_LISTENING,    /* waiting for a client (accepted by accept_cb() in the background) */
  CLI_TASK_SESSION       /* CLI session running */
} cli_task_state_t;

static struct tcp_pcb *s_server_pcb = NULL;

/* The client waiting for the session slot (changed under the lwIP lock), when it arrived,
 * and whether the session's client still has to be probed for it. */
static struct tcp_pcb *volatile s_pending_pcb = NULL;
static volatile uint32_t s_pending_ms = 0U;
static volatile bool s_pending_probe_due = false;

static wifi_state_t s_wifi_state = WIFI_STATE_START;
static uint32_t s_wifi_state_ms = 0U; /* when the current state was entered */
static uint32_t s_wifi_task_ms = 0U;  /* last run of wifi_task() */

static cli_task_state_t s_cli_state = CLI_TASK_SERVER_START;
static uint32_t s_cli_state_ms = 0U; /* when the current state was entered */

#if CLI_WIFI_DIAG
static bool s_diag_scanning = false;
#endif

/* Milliseconds since boot. Wraps after ~49 days: compare as (uint32_t)(now - previous). */
static inline uint32_t millis(void)
{
  return to_ms_since_boot(get_absolute_time());
}

/*---------------------------------------------------------------------------------------
 * Waiting client (lwIP context unless noted)
 *-------------------------------------------------------------------------------------*/

/* Close a waiting client's connection; nothing calls back for it afterwards. Returns
 * ERR_ABRT when it had to be aborted (an lwIP callback must then return that). */
static err_t pending_close(struct tcp_pcb *pcb)
{
  err_t result = ERR_OK;

  tcp_arg(pcb, NULL);
  tcp_recv(pcb, NULL);
  tcp_err(pcb, NULL);
  if (tcp_close(pcb) != ERR_OK)
  {
    tcp_abort(pcb); /* out of memory for the FIN: drop the connection instead */
    result = ERR_ABRT;
  }

  return result;
}

/* Input from the waiting client is refused, so lwIP keeps it and delivers it again later:
 * once the client has the slot, to the session's transport. A close ends the wait. */
static err_t pending_recv_cb(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
  err_t result = ERR_MEM;

  (void)arg;
  (void)err;
  if (p == NULL)
  {
    s_pending_pcb = NULL;
    result = pending_close(pcb);
  }

  return result;
}

/* The waiting client reset the connection; lwIP has already freed it. */
static void pending_err_cb(void *arg, err_t err)
{
  (void)arg;
  (void)err;
  s_pending_pcb = NULL;
}

/* Main loop: give the slot to the waiting client once the session has ended. Attaching it
 * replaces its callbacks with the transport's, which then receives the input held back. */
static void pending_promote(void)
{
  struct tcp_pcb *pcb;

  cyw43_arch_lwip_begin();
  pcb = s_pending_pcb;
  if (pcb != NULL)
  {
    s_pending_pcb = NULL;
    s_pending_probe_due = false;
    if (cli_demo_accept(pcb))
    {
      printf("Client connected\n");
    }
    else
    {
      /* Not reached: called only with the slot free, and accept_cb() lets nobody take the
       * slot while a client waits. */
      (void)pending_close(pcb);
    }
  }
  cyw43_arch_lwip_end();
}

/* Main loop: the session's client did not drop the connection, so the session keeps the
 * slot and the waiting client is turned away. */
static void pending_refuse(void)
{
  struct tcp_pcb *pcb;

  cyw43_arch_lwip_begin();
  pcb = s_pending_pcb;
  if (pcb != NULL)
  {
    s_pending_pcb = NULL;
    s_pending_probe_due = false;
    (void)pending_close(pcb);
    printf("Waiting client refused: the current session is still active\n");
  }
  cyw43_arch_lwip_end();
}

/* Main loop, while a session runs and a client waits: probe the session's client once,
 * then give it CLI_TELNET_PENDING_TIMEOUT_MS to answer with a reset (which ends the
 * session, and LISTENING then promotes the waiting client). */
static void pending_check(void)
{
  if (s_pending_probe_due)
  {
    s_pending_probe_due = false;
    cli_demo_probe();
  }
  else if ((uint32_t)(millis() - s_pending_ms) >= CLI_TELNET_PENDING_TIMEOUT_MS)
  {
    pending_refuse();
  }
  else
  {
    /* Waiting for the probe's outcome. */
  }
}

static err_t accept_cb(void *arg, struct tcp_pcb *client_pcb, err_t err)
{
  err_t result = ERR_OK;

  (void)arg;
  if (err != ERR_OK || client_pcb == NULL)
  {
    result = ERR_VAL;
  }
  else if (s_pending_pcb == NULL && cli_demo_accept(client_pcb))
  {
    /* The connection's callbacks are registered: cli_task() starts the session. */
    printf("Client connected\n");
  }
  else if (s_pending_pcb == NULL)
  {
    /* A session runs: this client waits while cli_task() checks the session's client. Its
     * callbacks are in place before lwIP can report anything for the connection. */
    tcp_arg(client_pcb, NULL);
    tcp_recv(client_pcb, pending_recv_cb);
    tcp_err(client_pcb, pending_err_cb);
    s_pending_ms = millis();
    s_pending_probe_due = true;
    s_pending_pcb = client_pcb;
    printf("Client waiting: checking the current session\n");
  }
  else
  {
    /* A client already waits (it goes first): refuse this one. */
    tcp_abort(client_pcb);
    result = ERR_ABRT;
  }

  return result;
}

/*---------------------------------------------------------------------------------------
 * WiFi
 *-------------------------------------------------------------------------------------*/

#if CLI_WIFI_DIAG
/* Print the configured access point as the scan reports it.
 * sec bits: 4 = WPA2 (RSN), 2 = WPA, 1 = privacy. */
static int wifi_diag_scan_cb(void *env, const cyw43_ev_scan_result_t *result)
{
  (void)env;
  if (result != NULL && result->ssid_len == strlen(CLI_WIFI_SSID) &&
      memcmp(result->ssid, CLI_WIFI_SSID, result->ssid_len) == 0)
  {
    printf("DIAG AP %02x:%02x:%02x:%02x:%02x:%02x chan %u rssi %d sec 0x%x\n",
           result->bssid[0], result->bssid[1], result->bssid[2],
           result->bssid[3], result->bssid[4], result->bssid[5],
           result->channel, result->rssi, result->auth_mode);
  }
  return 0;
}

/* Start a scan once joined, so the scan cannot change how the join itself behaves. The scan
 * runs in the background; results arrive through wifi_diag_scan_cb(). */
static void wifi_diag_scan_start(void)
{
  cyw43_wifi_scan_options_t opts = {0};

  printf("DIAG scanning for %s ...\n", CLI_WIFI_SSID);
  s_diag_scanning = (cyw43_wifi_scan(&cyw43_state, &opts, NULL, wifi_diag_scan_cb) == 0);
  if (!s_diag_scanning)
  {
    printf("DIAG scan could not start\n");
  }
}

/* Report the end of the scan started by wifi_diag_scan_start(). */
static void wifi_diag_scan_poll(void)
{
  if (s_diag_scanning && !cyw43_wifi_scan_active(&cyw43_state))
  {
    s_diag_scanning = false;
    printf("DIAG scan done\n");
  }
}
#endif

/* Readable name of a link status (cyw43_tcpip_link_status_name() is not public). */
static const char *wifi_link_name(int link)
{
  const char *name;

  switch (link)
  {
  case CYW43_LINK_DOWN:
    name = "down";
    break;
  case CYW43_LINK_JOIN:
    name = "joining";
    break;
  case CYW43_LINK_NOIP:
    name = "no ip";
    break;
  case CYW43_LINK_UP:
    name = "up";
    break;
  case CYW43_LINK_FAIL:
    name = "link fail";
    break;
  case CYW43_LINK_NONET:
    name = "no network";
    break;
  case CYW43_LINK_BADAUTH:
    name = "bad auth";
    break;
  default:
    name = "unknown";
    break;
  }

  return name;
}

/* The station's IPv4 address, as text. */
static const char *wifi_address(void)
{
  return ip4addr_ntoa(netif_ip4_addr(&cyw43_state.netif[CYW43_ITF_STA]));
}

/* Enter a state: stamp its entry time and run its entry actions. */
static void wifi_set_state(wifi_state_t state)
{
  s_wifi_state = state;
  s_wifi_state_ms = millis();
#if CLI_WIFI_DIAG
  if (state == WIFI_STATE_CONNECTED)
  {
    cyw43_state.trace_flags &= ~CYW43_TRACE_ASYNC_EV;
    wifi_diag_scan_start();
  }
  else
  {
    cyw43_state.trace_flags |= CYW43_TRACE_ASYNC_EV; /* log every WiFi event until joined */
  }
#endif
}

/* Join the WiFi network and keep it joined, without blocking: each call returns at once, and
 * every CLI_WIFI_TASK_PERIOD_MS the state machine checks the link and moves on.
 *
 * Sessions across an interruption: the address is kept while the link is down, so a session
 * survives a short interruption. If the address changes, lwIP aborts the connections bound
 * to the old one, and those sessions end. A client that is unreachable is dropped through
 * keepalive. */
static void wifi_task(void)
{
  uint32_t now = millis();
  int link;

  if ((uint32_t)(now - s_wifi_task_ms) >= CLI_WIFI_TASK_PERIOD_MS)
  {
    s_wifi_task_ms = now;
#if CLI_WIFI_DIAG
    wifi_diag_scan_poll();
#endif
    /* Cheap: reads the driver's join state and the netif flags, no bus traffic. */
    link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);

    switch (s_wifi_state)
    {
    case WIFI_STATE_START:
      printf("Connecting to %s ...\n", CLI_WIFI_SSID);
      /* Entered before the join starts, so its entry actions cover the join's first events. */
      wifi_set_state(WIFI_STATE_JOINING);
      /* Only starts the join: its progress shows in the link status on the next runs. */
      if (cyw43_arch_wifi_connect_async(CLI_WIFI_SSID, CLI_WIFI_PASSWORD,
                                        CYW43_AUTH_WPA2_AES_PSK) != 0)
      {
        printf("WiFi join could not start, retrying\n");
        wifi_set_state(WIFI_STATE_RETRY_WAIT);
      }
      break;

    case WIFI_STATE_JOINING:
      if (link == CYW43_LINK_UP)
      {
        printf("\nWiFi connected: %s (telnet port %u)\n", wifi_address(), CLI_TELNET_PORT);
        wifi_set_state(WIFI_STATE_CONNECTED);
      }
      else if (link < 0)
      {
        /* CYW43_LINK_FAIL, NONET or BADAUTH: this attempt is over. */
        printf("WiFi connection failed: %s, retrying\n", wifi_link_name(link));
        wifi_set_state(WIFI_STATE_RETRY_WAIT);
      }
      else if ((uint32_t)(now - s_wifi_state_ms) >= CLI_WIFI_JOIN_TIMEOUT_MS)
      {
        printf("WiFi connection timed out, retrying\n");
        wifi_set_state(WIFI_STATE_RETRY_WAIT);
      }
      else
      {
        /* CYW43_LINK_DOWN, JOIN or NOIP (waiting for DHCP): still in progress. */
      }
      break;

    case WIFI_STATE_CONNECTED:
      if (link == CYW43_LINK_UP)
      {
        /* Joined with an address. */
      }
      else if (link <= CYW43_LINK_DOWN)
      {
        /* Disconnected by the access point (or a failure): nothing rejoins on its own. */
        printf("WiFi connection lost (%s)\n", wifi_link_name(link));
        wifi_set_state(WIFI_STATE_START);
      }
      else
      {
        /* CYW43_LINK_JOIN: the signal was lost and the WiFi chip is rejoining by itself.
         * CYW43_LINK_NOIP: the address was lost and DHCP is getting one again. */
        printf("WiFi link interrupted (%s), waiting for it to recover\n", wifi_link_name(link));
        wifi_set_state(WIFI_STATE_REJOINING);
      }
      break;

    case WIFI_STATE_REJOINING:
      if (link == CYW43_LINK_UP)
      {
        printf("\nWiFi reconnected: %s (telnet port %u)\n", wifi_address(), CLI_TELNET_PORT);
        wifi_set_state(WIFI_STATE_CONNECTED);
      }
      else if (link <= CYW43_LINK_DOWN)
      {
        printf("WiFi connection lost (%s)\n", wifi_link_name(link));
        wifi_set_state(WIFI_STATE_START);
      }
      else if ((uint32_t)(now - s_wifi_state_ms) >= CLI_WIFI_JOIN_TIMEOUT_MS)
      {
        /* The chip's own rejoin (or DHCP) has not completed: nothing guarantees it will. */
        printf("WiFi link did not recover, joining again\n");
        wifi_set_state(WIFI_STATE_START);
      }
      else
      {
        /* Still recovering. */
      }
      break;

    case WIFI_STATE_RETRY_WAIT:
      if ((uint32_t)(now - s_wifi_state_ms) >= CLI_WIFI_RETRY_DELAY_MS)
      {
        wifi_set_state(WIFI_STATE_START);
      }
      break;

    default:
      wifi_set_state(WIFI_STATE_START);
      break;
    }
  }
}

/*---------------------------------------------------------------------------------------
 * Telnet server and CLI sessions
 *-------------------------------------------------------------------------------------*/

/* Create the telnet listen PCB. It is bound to any address, so it can be created before
 * WiFi is up and keeps working across a rejoin (also with a new IP). Every failure path
 * frees the PCB, so a failed start can simply be retried. */
static bool telnet_server_start(void)
{
  bool listening = false;
  struct tcp_pcb *pcb;

  cyw43_arch_lwip_begin();
  pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
  if (pcb == NULL)
  {
    printf("tcp_new failed\n");
  }
  else
  {
    err_t err = tcp_bind(pcb, IP_ANY_TYPE, CLI_TELNET_PORT);
    if (err != ERR_OK)
    {
      printf("tcp_bind failed: %d\n", err);
      tcp_close(pcb);
    }
    else
    {
      s_server_pcb = tcp_listen_with_backlog(pcb, 1);
      if (s_server_pcb == NULL)
      {
        printf("tcp_listen failed\n");
        tcp_close(pcb); /* not freed by a failed tcp_listen() */
      }
      else
      {
        tcp_accept(s_server_pcb, accept_cb);
        listening = true;
      }
    }
  }
  cyw43_arch_lwip_end();

  if (listening)
  {
    printf("Telnet server listening on port %u\n", CLI_TELNET_PORT);
  }

  return listening;
}

static void cli_set_state(cli_task_state_t state)
{
  s_cli_state = state;
  s_cli_state_ms = millis();
}

/* Run the telnet server and its CLI sessions, without blocking: one session at a time; when
 * it ends the next client is accepted. Runs on every pass of the main loop, for the lowest
 * keystroke latency. */
static void cli_task(void)
{
  switch (s_cli_state)
  {
  case CLI_TASK_SERVER_START:
    if (telnet_server_start())
    {
      cli_set_state(CLI_TASK_LISTENING);
    }
    else
    {
      printf("Telnet server start failed, retrying\n");
      cli_set_state(CLI_TASK_SERVER_RETRY);
    }
    break;

  case CLI_TASK_SERVER_RETRY:
    if ((uint32_t)(millis() - s_cli_state_ms) >= CLI_SERVER_RETRY_DELAY_MS)
    {
      cli_set_state(CLI_TASK_SERVER_START);
    }
    break;

  case CLI_TASK_LISTENING:
    if (cli_demo_client_waiting())
    {
      /* A client is attached (by accept_cb(), or promoted below): start its session. */
      cli_demo_setup();
      cli_set_state(CLI_TASK_SESSION);
    }
    else if (s_pending_pcb != NULL)
    {
      /* The slot is free and a client waited for it: its session starts on the next pass. */
      pending_promote();
    }
    else
    {
      /* Nobody connected. */
    }
    break;

  case CLI_TASK_SESSION:
    cli_demo_poll();
    if (cli_demo_is_running() == 0U)
    {
      /* Closed by cli_demo_shutdown(), which also frees the slot for the next client. */
      printf("Client disconnected\n");
      cli_set_state(CLI_TASK_LISTENING);
    }
    else if (s_pending_pcb != NULL)
    {
      pending_check();
    }
    else
    {
      /* Session running, nobody waiting. */
    }
    break;

  default:
    /* Unreachable: resume from what actually exists, so the listen PCB is never created twice. */
    if (s_server_pcb == NULL)
    {
      cli_set_state(CLI_TASK_SERVER_START);
    }
    else if (cli_demo_is_running() != 0U)
    {
      cli_set_state(CLI_TASK_SESSION);
    }
    else
    {
      cli_set_state(CLI_TASK_LISTENING);
    }
    break;
  }
}

int main(void)
{
  int result = -1; /* main() only returns when the WiFi chip could not be initialised */
  uint32_t start;

  stdio_init_all();

  start = millis();
  while (!stdio_usb_connected() && (uint32_t)(millis() - start) < CLI_USB_WAIT_MS)
  {
    /* waiting for USB CDC enumeration */
  }

  if (cyw43_arch_init())
  {
    printf("cyw43_arch_init failed\n");
  }
  else
  {
    cyw43_arch_enable_sta_mode();

    /* Superloop: no task blocks or sleeps */
    while (1)
    {
      wifi_task();
      cli_task();
      cyw43_arch_poll(); /* no-op with threadsafe_background; required with the poll arch */
    }
  }

  return result;
}

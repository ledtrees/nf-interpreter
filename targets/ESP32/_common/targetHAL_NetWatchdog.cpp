//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// LEDTREES: network watchdog.
//
// A board can go deaf: the CLR and lwIP run, the Wi-Fi driver keeps the link,
// but not a single frame gets to lwIP. MAIN of a kit did so when sockets with
// unread data held every receive buffer of the driver, and only a power cycle
// brought it back: the hang watchdog sees nothing wrong in this state.
//
// The sign is the counter of frames received by lwIP standing still while there
// is somebody to hear. Silence alone proves nothing, so a silent peer is asked:
// an ARP request is answered by any live host.
// - Station: the gateway is asked. RECONNECT_MS of silence force a reconnect,
//   which is usually enough; DEAF_STA_MS end in a panic with a coredump and a
//   reboot. Without a link silence is what it should be.
// - Access point: the associated clients are asked. The driver drops a vanished
//   client after 300 s, so silence longer than that with a client associated is
//   not explained by the client. There is nothing to reconnect.
//
// The reboot is allowed only after something was heard in this boot: a network
// that never answers does not turn into a reboot loop. An update that is not
// confirmed yet is left to the health monitor: a reboot could roll it back.
//
// The task is separate from the hang watchdog on purpose: calls to the Wi-Fi
// driver may block, and that must not stop the checks of the CLR and lwIP.

#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <esp_rom_sys.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <esp_wifi_ap_get_sta_list.h>
#include <lwip/etharp.h>
#include <lwip/netif.h>
#include <lwip/tcpip.h>

#include <NF_ESP32_Network.h>
#if CONFIG_NF_FEATURE_OTA
#include <targetHAL_Ota.h>
#endif

#define PERIOD_MS      5000
#define RECONNECT_MS   (60 * 1000)
#define DEAF_STA_MS    (180 * 1000)
#define DEAF_AP_MS     (360 * 1000)
// The first seconds of a boot (association, DHCP) do not count as hearing
#define HEARD_FRAMES   16

typedef struct
{
    const char *ifKey;
    netif_input_fn hook;
    netif_input_fn input;
    volatile uint32_t frames;
    // everything below belongs to the watchdog task
    uint32_t seenFrames;
    uint32_t silentMs;
} WatchedNetif;

static err_t StaInput(struct pbuf *p, struct netif *netif);
static err_t ApInput(struct pbuf *p, struct netif *netif);

static WatchedNetif s_sta = {"WIFI_STA_DEF", StaInput, NULL, 0, 0, 0};
static WatchedNetif s_ap = {"WIFI_AP_DEF", ApInput, NULL, 0, 0, 0};

// Clients of the access point to ask, written by the watchdog task for the next
// probe. A probe that is late reads a mixed list: at worst it asks nobody.
static esp_netif_pair_mac_ip_t s_clients[ESP_WIFI_MAX_CONN_NUM];
static volatile int s_clientCount;

// clients the last probe has found an address for; one with a static address is
// not in the lease table, cannot be asked, and its silence means nothing
static volatile int s_askedClients;

// Without a gateway there is nobody to ask, and silence means nothing. Once known
// it stays known for the boot: every disconnect clears the address, and a deaf
// station cannot get a new one, its DHCP requests are the question then.
static volatile bool s_hasGateway;

// the link may be down because of the reconnect forced here
static bool s_reconnectForced;

static err_t StaInput(struct pbuf *p, struct netif *netif)
{
    s_sta.frames++;
    return s_sta.input(p, netif);
}

static err_t ApInput(struct pbuf *p, struct netif *netif)
{
    s_ap.frames++;
    return s_ap.input(p, netif);
}

// esp_netif sets the input function anew every time the interface starts
static struct netif *Hook(WatchedNetif *watched, esp_netif_t **espNetif)
{
    *espNetif = esp_netif_get_handle_from_ifkey(watched->ifKey);
    if (*espNetif == NULL)
    {
        return NULL;
    }

    struct netif *netif = (struct netif *)esp_netif_get_netif_impl(*espNetif);
    if (netif == NULL || netif->input == NULL)
    {
        return NULL;
    }

    if (netif->input != watched->hook)
    {
        watched->input = netif->input;
        netif->input = watched->hook;
    }

    return netif_is_up(netif) && netif_is_link_up(netif) ? netif : NULL;
}

// Runs in the tcpip thread
static void Probe(void *ctx)
{
    (void)ctx;

    esp_netif_t *espNetif;

    struct netif *sta = Hook(&s_sta, &espNetif);
    if (sta != NULL)
    {
        if (!ip4_addr_isany(netif_ip4_gw(sta)))
        {
            s_hasGateway = true;
            if (s_sta.silentMs > 0)
            {
                etharp_request(sta, netif_ip4_gw(sta));
            }
        }
    }

    struct netif *ap = Hook(&s_ap, &espNetif);
    int count = s_clientCount;
    if (ap != NULL && count > 0)
    {
        int asked = 0;
        esp_netif_dhcps_get_clients_by_mac(espNetif, count, s_clients);
        for (int i = 0; i < count; i++)
        {
            ip4_addr_t ip = {s_clients[i].ip.addr};
            if (!ip4_addr_isany_val(ip))
            {
                etharp_request(ap, &ip);
                asked++;
            }
        }
        s_askedClients = asked;
    }
}

// true when nothing has been heard since the previous check
static bool IsSilent(WatchedNetif *watched)
{
    uint32_t frames = watched->frames;
    if (frames == watched->seenFrames)
    {
        return true;
    }

    watched->seenFrames = frames;
    watched->silentMs = 0;
    return false;
}

static void Reboot(const char *reason)
{
#if CONFIG_NF_FEATURE_OTA
    if (NF_Ota_IsPendingConfirm())
    {
        return;
    }
#endif

    esp_system_abort(reason);
}

static void ResetStation()
{
    s_sta.silentMs = 0;
    s_reconnectForced = false;
}

static void CheckStation()
{
    static wifi_ap_record_t ap;

    // The link is checked every time: a router that is switched off, or a leader
    // that reboots, is no reason to act
    if (!IsSilent(&s_sta) || !s_hasGateway || !NF_ESP32_IsToConnect ||
        (!s_reconnectForced && esp_wifi_sta_get_ap_info(&ap) != ESP_OK))
    {
        ResetStation();
        return;
    }

    s_sta.silentMs += PERIOD_MS;

    if (s_sta.seenFrames < HEARD_FRAMES)
    {
        return;
    }

    if (!s_reconnectForced && s_sta.silentMs >= RECONNECT_MS)
    {
        esp_rom_printf("[NET-WDT] nothing received for %d s, reconnecting\r\n", RECONNECT_MS / 1000);
        s_reconnectForced = true;
        // both calls: see Utilities::NativeWifiReconnect
        esp_wifi_disconnect();
        esp_wifi_connect();
    }
    else if (s_sta.silentMs >= DEAF_STA_MS)
    {
        Reboot("LEDTREES network watchdog: station receives nothing");
    }
}

static void CheckAccessPoint()
{
    static wifi_sta_list_t list;

    bool silent = IsSilent(&s_ap);
    if (!silent || esp_wifi_ap_get_sta_list(&list) != ESP_OK)
    {
        list.num = 0;
    }

    s_clientCount = 0;
    for (int i = 0; i < list.num; i++)
    {
        memcpy(s_clients[i].mac, list.sta[i].mac, sizeof(s_clients[i].mac));
        s_clients[i].ip.addr = 0;
    }
    s_clientCount = list.num;

    // Nobody is associated, or nobody could be asked: the time already counted is
    // kept, since clients of a deaf access point come and go
    if (list.num == 0)
    {
        s_askedClients = 0;
        return;
    }
    if (s_askedClients == 0)
    {
        return;
    }

    s_ap.silentMs += PERIOD_MS;

    if (s_ap.seenFrames >= HEARD_FRAMES && s_ap.silentMs >= DEAF_AP_MS)
    {
        Reboot("LEDTREES network watchdog: access point receives nothing");
    }
}

static void NetWatchdogTask(void *pvParameter)
{
    (void)pvParameter;

    while (true)
    {
        vTaskDelay(pdMS_TO_TICKS(PERIOD_MS));

        // the network is not initialised yet
        wifi_mode_t mode = WIFI_MODE_NULL;
        if (xTaskGetHandle(TCPIP_THREAD_NAME) == NULL || esp_wifi_get_mode(&mode) != ESP_OK)
        {
            continue;
        }

        // In AP+STA the station is only a probe of somebody else's network
        if (mode == WIFI_MODE_STA)
        {
            CheckStation();
        }
        else
        {
            ResetStation();
        }

        if (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA)
        {
            CheckAccessPoint();
        }
        else
        {
            s_ap.silentMs = 0;
            s_clientCount = 0;
        }

        // a full mailbox just skips a probe
        (void)tcpip_try_callback(Probe, NULL);
    }
}

extern "C" void NF_NetWatchdog_Start(void)
{
    // Core 0 with the network stack, above the CLR and below the hang watchdog
    xTaskCreatePinnedToCore(&NetWatchdogTask, "NetWatchdog", 3072, NULL, 9, NULL, 0);
}

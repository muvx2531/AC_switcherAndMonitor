#include "eth_probe.h"
#include "main.h"
#include "cmsis_os.h"
#include "debug_log.h"
#include "web_server.h"
#include "core/net.h"
#include "ipv4/ipv4.h"
#include "dhcp/dhcp_client.h"
#include "ipv4/arp.h"
#include "drivers/mac/stm32f4xx_eth_driver.h"
#include "drivers/phy/lan8742_driver.h"
#include <stdio.h>
#include <string.h>

extern ETH_HandleTypeDef heth;
extern ETH_DMADescTypeDef DMARxDscrTab[ETH_RX_DESC_CNT];
extern ETH_DMADescTypeDef DMATxDscrTab[ETH_TX_DESC_CNT];

#define DHCP_TIMEOUT_MS 10000U
#define FALLBACK_IP "192.168.0.223"
#define FALLBACK_MASK "255.255.255.0"
#define SLOT_DHCP     0U   /* address list entry owned by the DHCP client */
#define SLOT_FALLBACK 1U   /* static fallback lives beside it: DHCP keeps trying (0.13.0) */

static bool available;
static volatile bool powered;
static NetInterface *iface;
static DhcpClientContext dhcpContext;
static volatile bool dhcpTimedOut, dhcpRunning, usingFallback;
static uint16_t phyId1, phyId2;
static uint8_t macBytes[6];
static Ipv4Addr lastLoggedIp;
static uint8_t announceLeft;        /* gratuitous ARPs still to send */
static uint32_t lastAnnounceMs;
static bool lastLink;

/* CycloneTCP's weak default only sets pins for known evaluation boards. */
void stm32f4xxEthInitGpio(NetInterface *interface)
{
  (void)interface;
  __HAL_RCC_SYSCFG_CLK_ENABLE();
  SYSCFG->PMC |= SYSCFG_PMC_MII_RMII_SEL;
  HAL_ETH_MspInit(&heth);
}

/* Locally administered unicast MAC from a 64-bit FNV-1a hash of the 96-bit UID
 * (decision S7-2). Stable for the life of the chip. */
static void macFromUid(uint8_t mac[6])
{
  uint32_t uid[3] = {HAL_GetUIDw0(), HAL_GetUIDw1(), HAL_GetUIDw2()};
  const uint8_t *p = (const uint8_t *)uid;
  uint64_t h = 0xcbf29ce484222325ULL;
  for (unsigned int i = 0; i < sizeof(uid); i++) { h ^= p[i]; h *= 0x100000001b3ULL; }
  mac[0] = 0x02U;
  for (unsigned int i = 1; i < 6U; i++) mac[i] = (uint8_t)(h >> (8U * (i - 1U)));
}

/* Called from the CycloneTCP task with the stack locked: only set a flag. */
static void dhcpTimeoutEvent(DhcpClientContext *context, NetInterface *interface)
{
  (void)context; (void)interface;
  dhcpTimedOut = true;
}

/* "02:A2:C0:99:BD:88" (colons, as router DHCP lease pages use). */
static void formatMac(char out[18])
{
  (void)snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
      macBytes[0], macBytes[1], macBytes[2], macBytes[3], macBytes[4], macBytes[5]);
}

/* No lease yet: add the static fallback in its own address slot. The DHCP client
 * is NOT stopped; it keeps sending DISCOVER (back-off up to 64 s) so a board that
 * booted before its router (a 4G router takes 30-60 s) still gets a lease later.
 * The fallback is removed as soon as the lease is bound (dropFallback). */
static void applyFallback(void)
{
  Ipv4Addr ip, mask;
  if (ipv4StringToAddr(FALLBACK_IP, &ip) == NO_ERROR &&
      ipv4StringToAddr(FALLBACK_MASK, &mask) == NO_ERROR &&
      ipv4SetSubnetMaskEx(iface, SLOT_FALLBACK, mask) == NO_ERROR &&
      ipv4SetHostAddrEx(iface, SLOT_FALLBACK, ip) == NO_ERROR) {
    usingFallback = true;
    (void)DebugLog_Printf("ETH: no DHCP lease in %u s, static fallback %s/24 (DHCP keeps trying)\r\n",
        (unsigned)(DHCP_TIMEOUT_MS / 1000U), FALLBACK_IP);
  } else {
    (void)DebugLog_Printf("ETH: static fallback failed\r\n");
  }
}

static void dropFallback(void)
{
  (void)ipv4SetHostAddrEx(iface, SLOT_FALLBACK, IPV4_UNSPECIFIED_ADDR);
  (void)ipv4SetSubnetMaskEx(iface, SLOT_FALLBACK, IPV4_UNSPECIFIED_ADDR);
  usingFallback = false;
  (void)DebugLog_Printf("ETH: DHCP lease bound, static fallback removed\r\n");
}

/* The address in use: the DHCP lease when there is one, else the fallback. */
static void activeAddr(Ipv4Addr *ip, Ipv4Addr *mask, Ipv4Addr *gw)
{
  *ip = *mask = *gw = IPV4_UNSPECIFIED_ADDR;
  (void)ipv4GetHostAddrEx(iface, SLOT_DHCP, ip);
  if (*ip != IPV4_UNSPECIFIED_ADDR) {
    (void)ipv4GetSubnetMaskEx(iface, SLOT_DHCP, mask);
    (void)ipv4GetDefaultGatewayEx(iface, SLOT_DHCP, gw);
  } else if (usingFallback) {
    (void)ipv4GetHostAddrEx(iface, SLOT_FALLBACK, ip);
    (void)ipv4GetSubnetMaskEx(iface, SLOT_FALLBACK, mask);
  }
}

uint32_t EthProbe_ActiveAddr(void)
{
  Ipv4Addr ip, mask, gw;
  if (!available) return 0U;
  activeAddr(&ip, &mask, &gw);
  return (uint32_t)ip;
}

bool EthProbe_Start(void)
{
  uint32_t id1, id2;

  macFromUid(macBytes);
  /* Board LDO enable is active high per the available hardware design. */
  HAL_GPIO_WritePin(En_3v3_ETH_GPIO_Port, En_3v3_ETH_Pin, GPIO_PIN_SET);
  osDelay(100);
  heth.Instance = ETH;
  heth.Init.MACAddr = macBytes;
  heth.Init.MediaInterface = HAL_ETH_RMII_MODE;
  heth.Init.TxDesc = DMATxDscrTab;
  heth.Init.RxDesc = DMARxDscrTab;
  heth.Init.RxBuffLen = 1524;
  if (HAL_ETH_Init(&heth) != HAL_OK) {
    (void)DebugLog_Printf("ETH probe: MAC init failed, HAL error 0x%08lX\r\n", (unsigned long)heth.ErrorCode);
    return false;
  }
  if (HAL_ETH_ReadPHYRegister(&heth, 0, 2, &id1) != HAL_OK ||
      HAL_ETH_ReadPHYRegister(&heth, 0, 3, &id2) != HAL_OK) {
    (void)DebugLog_Printf("ETH probe: MDIO read failed\r\n");
    return false;
  }
  phyId1 = (uint16_t)id1; phyId2 = (uint16_t)id2;
  (void)DebugLog_Printf("ETH probe: PHY addr=0 ID=%04lX:%04lX\r\n", (unsigned long)id1, (unsigned long)id2);
  if (id1 != 0x0007U || (id2 & 0xfff0U) != 0xc130U) {
    (void)DebugLog_Printf("ETH probe: unexpected PHY ID\r\n");
    return false;
  }
  /* Release the HAL MAC before CycloneTCP takes ownership of MAC and IRQ. */
  if (HAL_ETH_DeInit(&heth) != HAL_OK) return false;
  error_t error = netInit();
  if (error != NO_ERROR) {
    (void)DebugLog_Printf("ETH: netInit failed %ld\r\n", (long)error);
    return false;
  }
  iface = netGetDefaultInterface();
  MacAddr macAddress;
  memcpy(macAddress.b, macBytes, sizeof(macBytes));
  error = netSetDriver(iface, &stm32f4xxEthDriver);
  if (!error) error = netSetPhyDriver(iface, &lan8742PhyDriver);
  if (!error) error = netSetMacAddr(iface, &macAddress);
  if (!error) error = netConfigInterface(iface);
  if (error) {
    (void)DebugLog_Printf("ETH: network init failed %ld\r\n", (long)error);
    return false;
  }
  char macText[18];
  formatMac(macText);
  (void)DebugLog_Printf("ETH: MAC %s (from STM32 UID)\r\n", macText);

  DhcpClientSettings dhcpSettings;
  dhcpClientGetDefaultSettings(&dhcpSettings);
  dhcpSettings.interface = iface;
  dhcpSettings.ipAddrIndex = SLOT_DHCP;
  dhcpSettings.rapidCommit = FALSE;
  dhcpSettings.timeout = DHCP_TIMEOUT_MS;
  dhcpSettings.timeoutEvent = dhcpTimeoutEvent;
  error = dhcpClientInit(&dhcpContext, &dhcpSettings);
  if (!error) error = dhcpClientStart(&dhcpContext);
  if (error) {
    (void)DebugLog_Printf("ETH: DHCP start failed %ld, using fallback\r\n", (long)error);
    applyFallback();
  } else {
    dhcpRunning = true;
    (void)DebugLog_Printf("ETH: DHCP started (fallback %s added after %u s, DHCP keeps trying)\r\n", FALLBACK_IP,
        (unsigned)(DHCP_TIMEOUT_MS / 1000U));
  }
  available = true;
  powered = true;
  if (!WebServer_Start(iface))
    (void)DebugLog_Printf("WEB: HTTP server start failed\r\n");
  return true;
}

void EthProbe_Report(void)
{
  if (!available) return;
  /* Fallback is added / removed here, outside the CycloneTCP task, to avoid self-locking.
   * The timeout event fires again whenever the client restarts from INIT (lease lost). */
  bool bound = dhcpRunning && dhcpClientGetState(&dhcpContext) == DHCP_STATE_BOUND;
  if (dhcpTimedOut) {
    dhcpTimedOut = false;
    if (!bound && !usingFallback) applyFallback();
  }
  if (bound && usingFallback) dropFallback();
  Ipv4Addr ip, mask, gw;
  activeAddr(&ip, &mask, &gw);
  if (ip != lastLoggedIp) {
    char text[16];
    lastLoggedIp = ip;
    (void)DebugLog_Printf("ETH: address %s (%s)\r\n", ipv4AddrToString(ip, text),
        usingFallback ? "static fallback" : "DHCP");
    announceLeft = 3U;
  }
  /* Gratuitous ARP (3 x, 1 s apart) when the address is set or the link comes up.
   * A PC that tried to reach us before we had an address marks us unreachable and
   * waits ~60 s before asking again (Windows); the announcement updates its cache. */
  bool link = powered && iface->linkState;
  if (link && !lastLink) announceLeft = 3U;
  lastLink = link;
  uint32_t nowMs = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
  if (announceLeft && link && ip != IPV4_UNSPECIFIED_ADDR && nowMs - lastAnnounceMs >= 1000U) {
    osAcquireMutex(&netMutex);
    (void)arpSendRequest(iface, ip, &MAC_BROADCAST_ADDR);
    osReleaseMutex(&netMutex);
    lastAnnounceMs = nowMs;
    announceLeft--;
  }
}

/* Direct MDIO read with a bound (the CycloneTCP PHY driver busy-waits forever on a
 * PHY that does not answer). MAC clock and MDC/MDIO pins must be enabled. */
static bool mdioRead(uint32_t reg, uint16_t *value)
{
  uint32_t cr = ETH->MACMIIAR & ETH_MACMIIAR_CR;
  if (cr == 0U) cr = ETH_MACMIIAR_CR_Div102;   /* HCLK 150-168 MHz */
  ETH->MACMIIAR = (0U << 11) | ((reg & 0x1FU) << 6) | cr | ETH_MACMIIAR_MB;
  for (unsigned int i = 0; i < 100000U; i++) {
    if ((ETH->MACMIIAR & ETH_MACMIIAR_MB) == 0U) { *value = (uint16_t)ETH->MACMIIDR; return true; }
  }
  return false;
}

static void releasePins(void)
{
  /* RMII + MDC/MDIO back to reset state (analog) so nothing drives the unpowered PHY. */
  HAL_GPIO_DeInit(GPIOC, GPIO_PIN_1 | GPIO_PIN_4 | GPIO_PIN_5);
  HAL_GPIO_DeInit(GPIOA, GPIO_PIN_1 | GPIO_PIN_2 | GPIO_PIN_7);
  HAL_GPIO_DeInit(GPIOB, GPIO_PIN_11 | GPIO_PIN_12 | GPIO_PIN_13);
}

bool EthProbe_Suspend(void)
{
  if (!available || !powered) return false;
  if (dhcpRunning) { (void)dhcpClientStop(&dhcpContext); dhcpRunning = false; }
  (void)netStopInterface(iface);                 /* link down, IRQ off, no more nicTick */
  osAcquireMutex(&netMutex);
  ETH->DMAOMR &= ~(ETH_DMAOMR_ST | ETH_DMAOMR_SR);
  ETH->MACCR &= ~(ETH_MACCR_TE | ETH_MACCR_RE);
  releasePins();
  __HAL_RCC_ETHMAC_CLK_DISABLE();
  __HAL_RCC_ETHMACTX_CLK_DISABLE();
  __HAL_RCC_ETHMACRX_CLK_DISABLE();
  powered = false;
  osReleaseMutex(&netMutex);
  HAL_GPIO_WritePin(En_3v3_ETH_GPIO_Port, En_3v3_ETH_Pin, GPIO_PIN_RESET);
  (void)DebugLog_Printf("ETH: suspended, +3.3V_ETH off\r\n");
  return true;
}

bool EthProbe_Resume(void)
{
  if (!available || powered) return false;
  HAL_GPIO_WritePin(En_3v3_ETH_GPIO_Port, En_3v3_ETH_Pin, GPIO_PIN_SET);
  osDelay(100);                                   /* LAN8742 power-on reset */
  HAL_ETH_MspInit(&heth);                         /* pins back to AF11 */
  __HAL_RCC_ETHMAC_CLK_ENABLE();
  uint16_t id1 = 0, id2 = 0;
  bool phyOk = false;
  for (unsigned int tries = 0; tries < 10U && !phyOk; tries++) {
    phyOk = mdioRead(2U, &id1) && mdioRead(3U, &id2) && id1 == 0x0007U && (id2 & 0xFFF0U) == 0xC130U;
    if (!phyOk) osDelay(50);
  }
  if (!phyOk) {
    (void)DebugLog_Printf("ETH: resume failed, PHY not answering (%04X:%04X)\r\n", id1, id2);
    releasePins();
    __HAL_RCC_ETHMAC_CLK_DISABLE();
    HAL_GPIO_WritePin(En_3v3_ETH_GPIO_Port, En_3v3_ETH_Pin, GPIO_PIN_RESET);
    return false;
  }
  osAcquireMutex(&netMutex);
  error_t error = iface->nicDriver->init(iface);  /* MAC reset, descriptors, PHY init */
  osReleaseMutex(&netMutex);
  if (!error) error = netStartInterface(iface);
  if (error) {
    (void)DebugLog_Printf("ETH: resume failed, driver init %ld\r\n", (long)error);
    return false;
  }
  powered = true;
  dhcpTimedOut = false;                           /* fallback (if any) stays in its slot meanwhile */
  if (dhcpClientStart(&dhcpContext) == NO_ERROR) dhcpRunning = true;
  (void)DebugLog_Printf("ETH: resumed (DHCP restarted%s)\r\n", usingFallback ? ", static fallback kept" : "");
  return true;
}

void EthProbe_GetInfo(EthInfo *info)
{
  memset(info, 0, sizeof(*info));
  formatMac(info->mac);
  info->phyId1 = phyId1; info->phyId2 = phyId2;
  if (!available) return;
  Ipv4Addr ip, mask, gw;
  activeAddr(&ip, &mask, &gw);
  info->available = true;
  info->powered = powered;
  info->link = powered && iface->linkState;
  info->dhcp = dhcpRunning && dhcpClientGetState(&dhcpContext) == DHCP_STATE_BOUND;
  info->addressValid = ip != IPV4_UNSPECIFIED_ADDR;
  if (info->addressValid) {
    ipv4AddrToString(ip, info->ip);
    ipv4AddrToString(mask, info->mask);
    if (gw != IPV4_UNSPECIFIED_ADDR) ipv4AddrToString(gw, info->gw);
  }
}

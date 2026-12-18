// Gotek_SuperMini_Webby.ino  "Webby-0.1"  (WiFi / web edition of the Super Mini dongle)
// ============================================================================
// SIBLING of Gotek_SuperMini.ino (the base, v3.5.x). SAME proven core  USB-MSC
// ramdisk, build_volume, hardDetach/hardAttach, ESP-NOW + owner-lock, TCP app
// protocol  all reused verbatim. Webby ADDS a WiFi/web layer on top:
//
//    Two modes, flipped from the web page or a config file:
//       - WIFI   : joins your home WiFi (STA). Web page + app over the LAN.
//       - ESPNOW : own AP on ch6 + ESP-NOW (base behaviour). GTi can drive it.
//                  The web page is still served on the AP at 192.168.4.1.
//     "Revert to ESP-NOW" == "back to AP mode" (ESP-NOW lives on the AP channel).
//    A dependency-free web front end (ESP32 core WebServer / ESPmDNS / DNSServer):
//       GET  /            -> the "Load Image" + Wi-Fi page
//       GET  /status      -> {loaded,name,size,mode,ip}   (polled for live sync)
//       POST /upload      -> multipart ADF -> ramdisk -> re-insert to the Amiga
//       POST /eject       -> eject
//       POST /savewifi    -> save home creds, mode=WIFI, reboot
//       POST /espnow      -> mode=ESPNOW, reboot (back to AP + ESP-NOW)
//    Owner-lock is NOT always-on here (Webby = home-LAN trust). The base's
//     owner-lock code is still compiled and usable in ESPNOW mode, but a fresh
//     Webby is unlocked; locking is meant to be enrolled from the GTi later.
//     1.6.13: once the dongle HAS an owner the lock also covers the disk path in
//     ESP-NOW mode (AP, TCP 3333, the page), and the dongle can get its own AP
//     name/password - see lockActive(), applyApConfig() and the 0x0B-0x0E commands.
//
// *** UNTESTED  compiled/flashed by the owner. No external libraries needed. ***
//
// Board / IDE settings (identical to the base):
//   Board          : ESP32S3 Dev Module   (Super Mini, ESP32-S3FH4R2)
//   USB Mode       : USB-OTG (TinyUSB)     USB CDC on Boot: DISABLED   MSC on Boot: Disabled
//   PSRAM          : QSPI PSRAM (2MB quad  NOT OPI)
//   Flash Size     : 4MB   Partition: Default 4MB w/ spiffs   CPU: 240MHz
// ============================================================================

#include <Arduino.h>
#include "USB.h"
#include "USBMSC.h"
#include "ESP32_NOW.h"
#include "WiFi.h"
#include <WiFiServer.h>
#include <WiFiClient.h>
#include <esp_mac.h>
#include "esp_wifi.h"
#include "esp_wifi_ap_get_sta_list.h"   // 1.6.13: station MAC <-> IP on our own AP (not pulled in by esp_wifi.h)
#include "esp_heap_caps.h"   // HD test: internal-heap readout
#include <LittleFS.h>
#include <Update.h>   // OMEGAWARE: web OTA
#include "esp_app_format.h"
#ifndef ESP_CHIP_ID_ESP32S3
#define ESP_CHIP_ID_ESP32S3 0x0009
#endif
#include <WebServer.h>     // WEBBY: built-in (ESP32 core)  no external lib
#include <ESPmDNS.h>       // WEBBY: gotekomega.local
#include <mdns.h>          // 1.6.11: mdns_delegate_hostname_add - the leader keeps its own name too
#include <DNSServer.h>     // WEBBY: captive portal in AP mode
#include <WiFiUdp.h>       // FLEET: UDP discovery beacon (home-WiFi only)
#include "../shared/app_page.h"    // UI unity: the one app of every device (FluxDrive's), gzipped (shared/app/make_app.py)
#include "../shared/app_fonts.h"   // UI unity: Inter, the app's font
#include "../shared/skin_tokens.h" // UI unity: the skin's eleven colours (/api/skin)

// 1.6.8: ONE source, TWO builds - the SuperMini and the Waveshare S3-Zero differ only in their status light.
//   0 = SuperMini  : two plain LEDs, red GPIO1 + blue GPIO2. GPIO21 is never touched.   (THIS sketch)
//   1 = S3-Zero    : one WS2812 colour LED on GPIO21. GPIO1/GPIO2 are left alone.        (../Gotek_Zero_Webby)
// Leave this at 0. The Zero build is its own sketch folder, Gotek_Zero_Webby, GENERATED from this file by
// its make_zero.py (only this line differs) - so each board compiles in its own folder and the two merged
// .bin files never overwrite each other. Edit here, then regenerate the Zero sketch.
// The version string says which one it is (Webby-1.6.8-supermini / Webby-1.6.8-zero), on the OLED, the web
// page and /api - so a dongle always tells you which image it runs.
#ifndef WEBBY_ZERO
#define WEBBY_ZERO     0
#endif
#if WEBBY_ZERO
#define WEBBY_BOARD    "zero"
#define WEBBY_KIND     2     // board kind on the wire (PAIR_REPLY/hello pad[2], /api status "board_id"): 1 SuperMini, 2 Zero, 3 XIAO
#else
#define WEBBY_BOARD    "supermini"
#define WEBBY_KIND     1
#endif
#define FW_VERSION     "Webby-1.6.16-" WEBBY_BOARD   // 1.6.16 (18 Dec 2026, Dimmy): the dongle keeps its DD disk across a power-off (the Amiga switches the dongle off with it, the RAM disk used to be lost) - a 901,120-byte ADF is saved to LittleFS (/LASTDISK.ADF + /LASTDISK.TXT with name + CRC32) once it is in, re-saved 3 s after the Amiga's last write, and put back in the RAM disk at boot before USB starts; eject or any other size forgets it; KEEP=ON|OFF in WEBBY.TXT, POST /api/keep, keep/kept in /status | 1.6.15 (16 Oct 2026, Dimmy): MODE per dongle (PREF=auto|standalone|link) + live fallback to the own AP when the home link drops, POST /api/mode, mode fields in status | 1.6.14 (16 Oct 2026, Dimmy): OTA guard - the dongle refuses a firmware image of another chip, flash size or board kind (GTIKIND marker), board id 1/2/3 in pair reply/hello/status, OTA replies 400/403/500/200 | 1.6.13 (12 Oct 2026, Dimmy): the owner lock covers the DISK path in ESP-NOW mode (Mez, after Kickstart: the lock only guarded pairing/eject, any screen or phone with gotek1234 could fling) - while the dongle has an owner and its AP password is still the default, only owner stations may join the AP (others are deauthed at the join, and swept every 2 s if they were already on), use TCP 3333 (0x05) or the mutating web routes (403) - a BOOT 5 s / SHARE window (both 2 min now, BOOT was 30 s) opens all of that to anyone for its duration, so a phone can get on and set a password; a dongle that fell back to ESP-NOW because the home join failed (= away from home) no longer enrols the first screen that scans - BOOT 5 s or SHARE opens it; /status and /api/system/info say locked + owners; the dongle gets its OWN AP name and password (its page, Wi-Fi tab, or an owner screen over TCP 0x0B SET_SSID / 0x0C SET_APPASS; also 0x0D LIST_OWNERS / 0x0E REMOVE_OWNER), once a password is set it is the gate and the MAC checks are off; an owner screen learns password + name in the pairing reply (pad[40]=0x5A), never the broadcast hello; BOOT 15 s wipes owners AND restores GotekOMEGA-XXXX / gotek1234; a new AP name/password is applied live (no reboot, the Amiga keeps its disk); WEBBY.TXT has one writer, so the device name survives a creds wipe | 1.6.12 (8 Oct 2026, Dimmy): a fling or browser upload that fails leaves the dongle cleanly EMPTY (no stale dirty map / load_id, nothing is wiped before the first payload byte, a header with no body no longer ejects the Amiga's disk or blocks 30 s) | Config-tab Save keeps the stored password (it used to write PASS= blank and reboot onto the own AP) | an aborted OTA can be retried without a power cycle | a home join that failed at boot is retried every 3 min while the dongle is idle | first fleet election after a full beacon round, peers stale after 5 missed beacons (was: every boot grabbed gotekomega.local for 12 s) | pairing reply says HD-capable + max image bytes (pad[1..6]) | /api/wifi/scan served, /api/wifi/status with the keys the page reads, rssi in /status | the shared page comes straight from firmware/shared (the dongle folders carried a copy from 4 Sep) | 1.6.11: the fleet leader answers to gotekomega.local AND its own gotekomega-xxxx.local | /status has "ap_mac" (the MAC a paired screen knows) | the phone's "sign in to network" window shows a short signpost (keep the network, then open 192.168.4.1 in the browser) instead of the app, which half-worked there - no disk upload, and it closed when you kept the network | 1.6.10: the dongle's page in Polish and Czech (PL, CS in the language bar; a browser set to either gets it automatically) | 1.6.9: the dongle's own page (192.168.4.1) fixed - real version, any disk image up to 1.75 MB, header fits a phone, accents back, every line translated, the real Wi-Fi name, links to the full interface / flasher / help | 1.6.8: SuperMini / S3-Zero builds from one source (WEBBY_ZERO); the Wi-Fi name really is unique now - GotekOMEGA-XXXX came out as GotekOMEGA-0000 on every dongle (the MAC was read before the radio had started) | 1.6.7: take-over check moved to TCP command 0x0A (0x07 is ENROLL in the fleet contract) | 1.6.6: two screens can share this dongle - SHARE from an owner screen opens pairing for one more screen (2 min); the dongle remembers which screen sent the disk, tells scanning screens, and asks before another screen takes it over (refuses while that screen's saves are not handed back, unless forced); save reports go to the screen that sent the disk | 1.6.5: deleting the dongle on its GTi puts it back to "looking for a new owner"; a dongle with no owner always accepts pairing (was: shut after the first pairing, never reopened, and shut 6 min after power-on)
#define ESPNOW_CHANNEL 6
//  Board profile 
// Runs on ANY ESP32-S3 with: >=2MB PSRAM (the RAM disk lives there), the native
// USB broken out to a usable connector (it IS the USB drive), and >=4MB flash.
// The SuperMini is just the cheapest board that packages those three. To port to
// another S3, override these pins for that board (an unused GPIO is fine  the
// LEDs are optional status, not required). Defaults = SuperMini.
// --- Status LEDs -----------------------------------------------------------
// 1.6.8: chosen by WEBBY_ZERO (top of the file). SuperMini build = two discrete LEDs (red GPIO1,
// blue GPIO2) only; S3-Zero build = the WS2812 on GPIO21 only. (Before 1.6.8 one image drove both, and
// the WS2812 output was switched off for everyone in 1.6.2 because it starved the SuperMini's ESP-NOW -
// so the Zero had no status light at all.)
#ifndef LED_RED
#define LED_RED        1      // SuperMini red
#endif
#ifndef LED_BLUE
#define LED_BLUE       2      // SuperMini blue
#endif
#ifndef LED_NP_PIN
#define LED_NP_PIN     21     // Zero WS2812 data
#endif
#ifndef LED_NP_SWAP_RG
#define LED_NP_SWAP_RG 1      // this Zero's pixel reads bytes R,G,B (green<->red)
#endif
#ifndef LED_NP_BRIGHT
#define LED_NP_BRIGHT  28     // 0..255, keep low
#endif
#ifndef LED_NP_ENABLE
#define LED_NP_ENABLE  WEBBY_ZERO     // 1.6.8: on in the Zero build only | 1.6.2: WS2812/RMT OFF by default - driving the pixel starved the ESP-NOW radio on the SuperMini (pairing died). Discrete red/blue LEDs unaffected. Set 1 only where you accept the wireless risk.
#endif
#ifndef BOOT_PIN
#define BOOT_PIN       0
#endif

#define AP_SSID     "GotekOMEGA"
#define AP_PASS     "gotek1234"
#define AP_IP       "192.168.4.1"
#define TCP_PORT    3333
#define MDNS_NAME   "gotekomega"  // FLEET master name -> gotekomega.local

// ESP-NOW packet types (unchanged from base)
#define PKT_PAIR_HELLO  0x05
#define PKT_PAIR_REPLY  0x14
#define PKT_DISK_EJECT  0x02
#define PKT_XIAO_READY  0x10
#define PKT_XIAO_DONE   0x12
#define PKT_XIAO_ERROR  0x13
#define PKT_XIAO_DIRTY  0x15
#define PKT_XIAO_STATUS 0x17
#define PKT_UNPAIR      0x16
#define PKT_SHARE       0x1A   // 1.6.6: an owner screen lets ONE more screen pair (pairing open 2 min)

#define SAVE_PROTO_VER  1
#define SAVE_SETTLE_MS  3000
#define SAVE_BEACON_MS  10000
#define STATUS_BEACON_MS 2500
#define TCP_CMD_ESCAPE  0xFFFFFFFFUL
#define CMD_GET_SAVE    0x01
#define CMD_GET_STATUS  0x02
#define CMD_EJECT       0x03
#define CMD_EJECT_FORCE 0x04
#define CMD_CLAIM       0x0A   // 1.6.7: was 0x07 = ENROLL in the fleet wire contract (#24). 1.6.6: a screen claims the dongle before sending a disk (mac[6], flags bit0=take over, len, name)
#define CMD_SET_NAME    0x06   // #24: set the pretty display name for the NEXT flung disk (g_loaded_name only; FAT12 stays DISK.ADF)
#define CMD_SET_SSID    0x0B   // 1.6.13: owner-only - rename the dongle's AP: len(1) + bytes (1..24 printable ASCII; 0 = back to GotekOMEGA-XXXX)
#define CMD_SET_APPASS  0x0C   // 1.6.13: owner-only - the AP password: len(1) + bytes (8..32 printable ASCII; 0 = back to gotek1234)
#define CMD_LIST_OWNERS 0x0D   // 1.6.13: owner-only -> 0x01, n, n x (mac[6], flags: bit0 = that is you)
#define CMD_REMOVE_OWNER 0x0E  // 1.6.13: owner-only - mac[6] -> 0x01 removed / 0x00 unknown; the last owner out reopens pairing
// Replies: 0x01 ok, 0x00 bad input, 0x05 = not an owner (the fleet contract's reject). 0x07/0x08/0x09 stay reserved for it.
//  FLEET: UDP discovery beacon (shared port: dongle, app, JC, browser-master) 
#define GTI_DISCO_PORT   51703
#define ALIVE_BEACON_MS  12000   // "I'm alive" cadence, home-WiFi only

#pragma pack(push,1)
struct PktHello  { uint8_t type; uint8_t mac[6]; char ip[16]; uint8_t pad[227]; };
struct PktSimple { uint8_t type; uint8_t pad[249]; };
struct PktDirty  { uint8_t type; uint32_t load_id; uint16_t dirty_count;
                   uint32_t image_size; uint32_t age_ms; uint8_t flags; uint8_t pad[234]; };
struct PktStatus { uint8_t type; uint8_t loaded; uint32_t load_id; uint32_t image_size; uint8_t pad[240]; };
#pragma pack(pop)

// FAT12 geometry
#define SECTOR_SIZE      512
#define TOTAL_SECTORS    3584   // HD: 1.75MB RAM disk (holds a 1.76MB HD ADF + FAT); leaves ~256KB PSRAM free on a 2MB board. Do NOT set to the full 2MB (4096)  ps_malloc can't take 100% of PSRAM.
#define RESERVED_SECTORS 1
#define SECTORS_PER_FAT  6
#define NUM_FATS         1
#define SECTORS_PER_CLUSTER 2   // HD: 1KB clusters -> ~2042 clusters, safely FAT12
#define ROOT_ENTRIES     64
#define ROOT_DIR_SECTORS 4
#define DATA_LBA         11
#define MAX_FILE_BYTES   ((uint32_t)(TOTAL_SECTORS-DATA_LBA)*SECTOR_SIZE)
#define ADF_DEFAULT_SIZE 901120

static uint8_t* g_disk = nullptr;

// Save-writeback state (unchanged from base)
#define IMG_MAX_SECTORS (TOTAL_SECTORS - DATA_LBA)
static uint8_t  g_dirty[(IMG_MAX_SECTORS+7)/8];
static uint8_t  g_snap [(IMG_MAX_SECTORS+7)/8];
static volatile uint16_t g_dirty_count   = 0;
static volatile uint32_t g_last_write_ms = 0;
static volatile uint32_t g_total_writes  = 0;
static uint32_t g_load_id    = 0;
static uint32_t g_image_size = ADF_DEFAULT_SIZE;
static uint32_t g_next_beacon_ms = 0;
static uint32_t g_next_status_ms = 0;
static inline bool dGet(const uint8_t*m,uint32_t i){return (m[i>>3]>>(i&7))&1;}
static inline void dSet(uint8_t*m,uint32_t i){m[i>>3]|=(uint8_t)(1u<<(i&7));}
static inline void dClr(uint8_t*m,uint32_t i){m[i>>3]&=(uint8_t)~(1u<<(i&7));}
static inline void wrLE32(uint8_t*p,uint32_t v);   // 1.6.12: used in the pairing reply before its definition
static portMUX_TYPE g_dirtyMux = portMUX_INITIALIZER_UNLOCKED;   // 1.6.12: g_dirty + g_dirty_count are touched from the USB task (onWrite) and from loop()
// 1.6.16: keep the loaded DD disk across a power-off (KEEP=ON|OFF in WEBBY.TXT, default ON). The state lives here because onWrite
// (USB task) feeds it; the code is in the "KEEP" block below the WEBBY.TXT writer.
static bool              g_keep_on       = true;
static volatile bool     g_keep_armed    = false;   // the loaded disk is a DD ADF that is to be kept on flash
static volatile bool     g_keep_dirty    = false;   // the RAM disk differs from the copy on flash (just inserted, or the Amiga wrote)
static volatile uint32_t g_keep_write_ms = 0;       // millis() of the insert / last Amiga write that made it dirty
static void keepForget();                           // eject and failed loads: drop the kept disk (defined below)
static void dirtyReset(){portENTER_CRITICAL(&g_dirtyMux);memset(g_dirty,0,sizeof(g_dirty));g_dirty_count=0;portEXIT_CRITICAL(&g_dirtyMux);g_last_write_ms=0;g_next_beacon_ms=0;}
static uint32_t crc32sw(uint32_t crc,const uint8_t*p,size_t n){
  crc=~crc;
  while(n--){crc^=*p++;for(int k=0;k<8;k++)crc=(crc>>1)^(0xEDB88320UL&(uint32_t)(-(int32_t)(crc&1)));}
  return ~crc;
}

// --- LED status HAL -------------------------------------------------------
// The rest of the firmware only calls setLeds()/ledRed()/ledBlue()/ledActivity();
// this maps the (red,blue) status onto whatever the board has  two discrete LEDs,
// or the Zero's single WS2812. LED=OFF in WEBBY.TXT silences it on either board.
static bool     g_led_enabled = true;
static bool     g_led_red = false, g_led_blue = false;
static uint32_t g_led_act_until = 0;   // activity pulse end (millis)

static void ledRender() {
  bool actv = ((int32_t)(g_led_act_until - millis()) > 0);
  // Discrete pair (SuperMini): the exact rule it always used.
  bool dred  = g_led_enabled && g_led_red;
  bool dblue = g_led_enabled && (g_led_blue || actv);
  // WS2812 (Zero): richer colour map with a distinct activity colour.
  uint8_t r=0,g=0,b=0;
  if (g_led_enabled) {
    if      (actv)                    { r=180; g=0;  b=200; }  // activity = magenta pulse (ADF arriving)
    else if (g_led_red && g_led_blue) { r=200; g=90; b=0;   }  // both  = amber (busy / unsaved writes)
    else if (g_led_red)               { r=220; g=0;  b=0;   }  // red   = fault / not paired
    else if (g_led_blue)              { r=0;   g=0;  b=220; }  // blue  = ready / disk loaded
    else                              { r=0;   g=16; b=0;   }  // idle  = dim green
  }
  uint8_t R=(uint16_t)r*LED_NP_BRIGHT/255, G=(uint16_t)g*LED_NP_BRIGHT/255, B=(uint16_t)b*LED_NP_BRIGHT/255;
  // Only touch the hardware when something changed (covers both outputs).
  uint32_t sig=((uint32_t)R<<16)|((uint32_t)G<<8)|B|((uint32_t)(dred?1:0)<<25)|((uint32_t)(dblue?1:0)<<24);
  static uint32_t last=0xFFFFFFFFu; if(sig==last) return; last=sig;
#if !WEBBY_ZERO
  digitalWrite(LED_RED,  dred ? HIGH : LOW);
  digitalWrite(LED_BLUE, dblue? HIGH : LOW);
#else
  (void)dred; (void)dblue;
#endif
#if LED_NP_ENABLE
#if LED_NP_SWAP_RG
  neopixelWrite(LED_NP_PIN, G, R, B);   // R/G swapped for this Zero's pixel
#else
  neopixelWrite(LED_NP_PIN, R, G, B);
#endif
#endif
}
static inline void ledRed(bool on){ g_led_red = on; ledRender(); }
static inline void ledBlue(bool on){ g_led_blue = on; ledRender(); }
static inline void setLeds(bool red, bool blue){ g_led_red = red; g_led_blue = blue; ledRender(); }
static inline void ledActivity(uint16_t ms=350){ g_led_act_until = millis() + ms; ledRender(); }
static inline void ledTick(){ ledRender(); }   // call each loop so time-based states refresh
static void ledInit(){
#if !WEBBY_ZERO
  pinMode(LED_RED, OUTPUT); pinMode(LED_BLUE, OUTPUT);   // WS2812 needs no pinMode
#endif
  ledRender();
}
static void oledStatus(const String& l0, const String& l1, const String& l2, const String& l3) {
  (void)l1;(void)l2;(void)l3;
  if (l0.startsWith("**") || l0.startsWith("Receiving") || l0.startsWith("Gotek") || l0.startsWith("LOADED")) setLeds(false,true);
  else if (l0.startsWith("Not paired")) setLeds(true,false);
}
static void oledProgress(uint32_t done, uint32_t total) {
  (void)total; static bool t=false; t=!t; ledBlue(t); (void)done;
}

// TinyUSB
extern "C" { bool tud_mounted(void); void tud_disconnect(void); void tud_connect(void); }
static USBMSC   MSC;
static bool     g_usb_online  = false;
static bool     g_disk_loaded = false;
static uint32_t g_rev_counter = 1;

static int32_t onRead(uint32_t lba, uint32_t off, void* buf, uint32_t n) {
  uint32_t s = lba*SECTOR_SIZE+off;
  if (s+n > TOTAL_SECTORS*SECTOR_SIZE) return 0;
  memcpy(buf, g_disk+s, n); return (int32_t)n;
}
static int32_t onWrite(uint32_t lba, uint32_t off, uint8_t* buf, uint32_t n) {
  uint32_t s = lba*SECTOR_SIZE+off;
  if (s+n > TOTAL_SECTORS*SECTOR_SIZE) return 0;
  memcpy(g_disk+s, buf, n);
  g_total_writes=g_total_writes+1;
  uint32_t first=s/SECTOR_SIZE, last=(s+n-1)/SECTOR_SIZE;
  uint32_t imgSecs=(g_image_size+SECTOR_SIZE-1)/SECTOR_SIZE;
  if(imgSecs>IMG_MAX_SECTORS)imgSecs=IMG_MAX_SECTORS;
  for(uint32_t l=first;l<=last;l++){
    if(l<DATA_LBA)continue;
    uint32_t i=l-DATA_LBA;
    if(i>=imgSecs)continue;
    if(g_keep_armed){ g_keep_write_ms=millis(); g_keep_dirty=true; }   // 1.6.16: loop() re-saves the disk once the Amiga has been quiet for 3 s
    portENTER_CRITICAL(&g_dirtyMux); if(!dGet(g_dirty,i)){dSet(g_dirty,i);g_dirty_count=g_dirty_count+1;} portEXIT_CRITICAL(&g_dirtyMux);
  }
  g_last_write_ms=millis();
  return (int32_t)n;
}
static void usbEventCb(void*,esp_event_base_t,int32_t,void*) {}
static void hardDetach() { MSC.mediaPresent(false); delay(100); tud_disconnect(); delay(500); g_usb_online=false; }
static void hardAttach() {
  char rev[8]; snprintf(rev,sizeof(rev),"%lu",(unsigned long)g_rev_counter++);
  MSC.productRevision(rev); MSC.mediaPresent(true); delay(50); tud_connect(); delay(200);
  g_usb_online=true;
}

// FAT12 writers
static inline void wr16(uint8_t*p,int o,uint16_t v){p[o]=(uint8_t)v;p[o+1]=(uint8_t)(v>>8);}
static inline void wr32(uint8_t*p,int o,uint32_t v){p[o]=(uint8_t)v;p[o+1]=(uint8_t)(v>>8);p[o+2]=(uint8_t)(v>>16);p[o+3]=(uint8_t)(v>>24);}
static void fat12_set(uint8_t*fat,uint16_t cl,uint16_t v){
  uint32_t i=(cl*3)/2;
  if((cl&1)==0){fat[i]=(uint8_t)(v&0xFF);fat[i+1]=(uint8_t)((fat[i+1]&0xF0)|((v>>8)&0x0F));}
  else{fat[i]=(uint8_t)((fat[i]&0x0F)|((v<<4)&0xF0));fat[i+1]=(uint8_t)((v>>4)&0xFF);}
}
// Write ONLY the boot sector + FAT + root dir (sectors 0..DATA_LBA-1). `wipeAll`
// controls whether the data region is cleared too. WEBBY streams the file straight
// into the data area first, then lays the metadata with wipeAll=false so the bytes
// already written survive. The base path uses wipeAll=true (fresh volume).
static void build_volume_ex(const char* outName, uint32_t fsz, bool wipeAll) {
  if (fsz>MAX_FILE_BYTES) fsz=MAX_FILE_BYTES;
  memset(g_disk, 0, (wipeAll ? (size_t)TOTAL_SECTORS*SECTOR_SIZE : (size_t)DATA_LBA*SECTOR_SIZE));
  uint8_t* bs=g_disk;
  bs[0]=0xEB;bs[1]=0x3C;bs[2]=0x90;memcpy(&bs[3],"MSDOS5.0",8);
  wr16(bs,11,SECTOR_SIZE);bs[13]=SECTORS_PER_CLUSTER;wr16(bs,14,RESERVED_SECTORS);bs[16]=NUM_FATS;
  wr16(bs,17,ROOT_ENTRIES);wr16(bs,19,TOTAL_SECTORS);bs[21]=0xF8;
  wr16(bs,22,SECTORS_PER_FAT);wr16(bs,24,32);wr16(bs,26,64);
  bs[36]=0x80;bs[38]=0x29;wr32(bs,39,0x12345678);
  memcpy(&bs[43],"ESP32MSC   ",11);memcpy(&bs[54],"FAT12   ",8);
  bs[510]=0x55;bs[511]=0xAA;
  uint8_t* fat=g_disk+RESERVED_SECTORS*SECTOR_SIZE;
  fat[0]=0xF8;fat[1]=0xFF;fat[2]=0xFF;
  uint32_t clb=(uint32_t)SECTORS_PER_CLUSTER*512; uint32_t need=(fsz+clb-1)/clb;
  for(uint32_t i=0;i<need;i++){ uint16_t c=(uint16_t)(2+i); fat12_set(fat,c,(i==(need-1))?0x0FFF:(c+1)); }
  uint8_t* root=fat+SECTORS_PER_FAT*SECTOR_SIZE;
  char n[8],e[3]; memset(n,' ',8); memset(e,' ',3);
  const char* dot=strrchr(outName,'.');
  size_t nl=dot?(size_t)(dot-outName):strlen(outName);
  for(size_t i=0;i<nl&&i<8;i++) n[i]=toupper(outName[i]);
  if(dot) for(size_t i=0;i<3&&dot[1+i];i++) e[i]=toupper(dot[1+i]);
  memcpy(&root[0],n,8);memcpy(&root[8],e,3);
  root[11]=0x20;wr16(root,26,2);wr32(root,28,fsz);
}
static void build_volume(const char* outName, uint32_t fsz){ build_volume_ex(outName,fsz,true); }

// #24: the pretty display name for the NEXT flung disk (set-next-name escape),
// consumed once when the disk lands. FAT12 root name stays constant (DISK.ADF).
static String g_next_name = "";
// 1.6.6: which screen put the current disk in (set by CMD_CLAIM just before a fling; all zero = unknown:
// an older screen, the web page, or nothing loaded). Other screens see it in the pairing reply ("in use by").
static uint8_t g_loader_mac[6]  = {0};
static char    g_loader_name[25] = {0};
static uint8_t g_claim_mac[6]   = {0};
static char    g_claim_name[25] = {0};
static bool    g_claim_pending  = false;
static uint32_t g_claim_ms      = 0;      // a claim only counts for the fling that follows it (20 s)
static void loaderClear(){ memset(g_loader_mac,0,6); g_loader_name[0]=0; }

// #24: a valid, legal 8.3 FAT name from any display string (upper alnum only,
// <=8 chars) + a constant .ADF  the FAT name is cosmetic (nothing reads it),
// so this keeps a long/odd upload filename from producing a garbage root entry.
static String to83(const String& in){
  const char* s=in.c_str(); const char* dot=strrchr(s,'.');
  size_t nl = dot ? (size_t)(dot-s) : in.length();
  String base;
  for(size_t i=0;i<nl && base.length()<8;i++){ char c=s[i];
    if((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')) base += (char)toupper(c); }
  if(base.length()==0) base="OMEGA";
  return base + ".ADF";
}

// Wireless DSK fix (1.6.3): like to83() but PRESERVES the real extension
// (ADF/DSK/IMG/DSD/...) so the FAT12 root advertises the correct format to
// FlashFloppy. A flung CPC .dsk used to be named DISK.ADF -> FF Error 34.
// Base is upper-alnum, <=8 chars; extension is upper-alnum, <=3 chars; ADF fallback.
static String to83keepext(const String& in){
  const char* s=in.c_str(); const char* dot=strrchr(s,'.');
  size_t nl = dot ? (size_t)(dot-s) : in.length();
  String base;
  for(size_t i=0;i<nl && base.length()<8;i++){ char c=s[i];
    if((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')) base += (char)toupper(c); }
  if(base.length()==0) base="OMEGA";
  String ext;
  if(dot){ for(size_t i=1;i<=3 && dot[i] && dot[i]!='.'; i++){ char c=dot[i];
    if((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')) ext += (char)toupper(c); } }
  if(ext.length()==0) ext="ADF";
  return base + "." + ext;
}

static String macToStr(const uint8_t* mac) {
  char buf[18];
  snprintf(buf,sizeof(buf),"%02X:%02X:%02X:%02X:%02X:%02X",mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
  return String(buf);
}

// State
static uint8_t _wave_mac[6] = {0};
static bool    _paired       = false;

// Owner lock (base)
#define MAX_OWNERS 4
static uint8_t  _owners[MAX_OWNERS][6] = {{0}};
static uint8_t  _owner_count   = 0;
static bool     g_enroll_open  = false;
static uint32_t g_enroll_until = 0;
static bool     g_fallback_espnow = false;   // 1.6.13: ESP-NOW because the home join FAILED = we are away from home (club day)
static String   g_ap_ssid = "", g_ap_pass = "";   // 1.6.13: the dongle's own AP name / password (APSSID= / APPASS= in WEBBY.TXT); empty = GotekOMEGA-XXXX / gotek1234
static uint32_t g_ap_reapply_ms = 0;              // 1.6.13: re-raise the AP with new settings at this time (after the reply has left)
static char     g_ap_name[25] = "GotekOMEGA";     // 1.6.9: the real AP name, shown on the page (1.6.13: up here, 24 chars max)
static void writeWebbyCfg();

// ESP-NOW receive queue
#define RX_PKT_SIZE 250
struct RxPkt { uint8_t data[RX_PKT_SIZE]; int len; uint8_t src[6]; };   // 1.6.4 (#24): src = the REAL sender MAC (radio header), not the payload claim
static QueueHandle_t _rxQueue = nullptr;
static void queuePacket(const uint8_t* data, int len, const uint8_t* src) {
  if (!_rxQueue) return;
  RxPkt pkt; int n = min(len, RX_PKT_SIZE);
  memcpy(pkt.data, data, n); pkt.len = n;
  if (src) memcpy(pkt.src, src, 6); else memset(pkt.src, 0, 6);   // 1.6.4: sender from the radio header
  xQueueSendFromISR(_rxQueue, &pkt, nullptr);
}
static void handleESPNOW(const uint8_t* data, int len, const uint8_t* src);

class XiaoPeer : public ESP_NOW_Peer {
public:
  XiaoPeer(const uint8_t* mac, uint8_t ch, wifi_interface_t iface, const uint8_t* lmk)
    : ESP_NOW_Peer(mac, ch, iface, lmk) {}
  ~XiaoPeer() { remove(); }
  bool add_peer() { return add(); }
  bool send_pkt(const uint8_t* d, size_t l) { return send(d, l); }
  void onReceive(const uint8_t* d, size_t l, bool b) override { queuePacket(d, (int)l, addr()); }   // 1.6.4: sender = this peer
  void onSent(bool) override {}
};
static XiaoPeer* _bcastPeer = nullptr;
static XiaoPeer* _wavePeer  = nullptr;
static void sendSimple(uint8_t type) {
  PktSimple pkt = {}; pkt.type = type;
  XiaoPeer* dst = _wavePeer ? _wavePeer : _bcastPeer;
  if (dst) dst->send_pkt((uint8_t*)&pkt, sizeof(pkt));
}

// Owner-lock helpers (base)
static bool isOwner(const uint8_t* mac){ for(int i=0;i<_owner_count;i++) if(memcmp(_owners[i],mac,6)==0) return true; return false; }
static bool addOwner(const uint8_t* mac){ if(isOwner(mac)) return true; if(_owner_count>=MAX_OWNERS) return false; memcpy(_owners[_owner_count],mac,6); _owner_count++; return true; }
static bool removeOwner(const uint8_t* mac){
  for(int i=0;i<_owner_count;i++) if(memcmp(_owners[i],mac,6)==0){
    for(int j=i;j<_owner_count-1;j++) memcpy(_owners[j],_owners[j+1],6);
    _owner_count--; return true; }
  return false;
}
static void saveOwners(){
  if(!LittleFS.begin(true)) return;
  File f=LittleFS.open("/XIAO_CONFIG.TXT","w"); if(!f) return;
  for(int i=0;i<_owner_count;i++) f.printf("WAVE_MAC=%s\n", macToStr(_owners[i]).c_str());
  f.close();
}
static void wipeOwners(){
  _owner_count=0; _paired=false; memset(_wave_mac,0,6);
  if(_wavePeer){ delete _wavePeer; _wavePeer=nullptr; }
  if(LittleFS.begin(true)) LittleFS.remove("/XIAO_CONFIG.TXT");
  g_ap_ssid = ""; g_ap_pass = ""; writeWebbyCfg(); g_ap_reapply_ms = millis() + 300;   // 1.6.13: BOOT 15 s also restores GotekOMEGA-XXXX / gotek1234
  oledStatus("Gotek OMEGA " FW_VERSION,"** WIPED **","All owners cleared","Hold BOOT to pair");
}
// 1.6.13: forget one owner (UNPAIR over ESP-NOW, REMOVE_OWNER over TCP). The last one out puts the dongle
// back to "looking for a new owner": 6 minutes of open pairing, exactly like a fresh dongle (1.6.5).
static bool dropOwner(const uint8_t* mac){
  if (!removeOwner(mac)) return false;
  saveOwners();
  if (memcmp(_wave_mac, mac, 6)==0) {
    if (_wavePeer) { delete _wavePeer; _wavePeer=nullptr; }
    if (_owner_count) memcpy(_wave_mac, _owners[0], 6); else memset(_wave_mac,0,6);
  }
  _paired = (_owner_count>0);
  if (_owner_count == 0) { g_enroll_open = true; g_enroll_until = millis() + 6UL*60UL*1000UL; }
  oledStatus("Gotek OMEGA " FW_VERSION, "Unpaired", String(_owner_count)+" owner(s)", "");
  return true;
}

static void handleESPNOW(const uint8_t* data, int len, const uint8_t* src) {
  if (len < 1) return;
  uint8_t type = data[0];
  // 1.6.4 (#24): owner decisions use the REAL sender (src, from the radio header),
  // never p->mac (a payload field anyone can fill in). The panel sends from its STA
  // interface and puts WiFi.macAddress() in p->mac, so for a genuine GTi the two are
  // equal and existing pairings carry over unchanged.
  static const uint8_t ZERO6[6] = {0,0,0,0,0,0};
  const bool haveSrc = src && memcmp(src, ZERO6, 6) != 0;
  if (type == PKT_PAIR_HELLO) {
    PktHello hp = {}; memcpy(&hp, data, min((size_t)len, sizeof(hp)));   // copy, then overwrite the claimed MAC with the real one
    if (haveSrc) memcpy(hp.mac, src, 6);
    const PktHello* p = &hp;
    // WEBBY note: Webby ships unlocked, so with no enrolled owners any GTi may pair
    // (g_enroll_open is forced true at boot in ESPNOW mode when _owner_count==0).
    bool known = isOwner(p->mac);
    if (!known) {
      // 1.6.5: an UNCLAIMED dongle (no owners) is always open - same rule as EJECT below (JFW).
      // Before, the door shut when the first GTi paired and was never reopened when that GTi
      // unpaired (deleted the dongle), and shut 6 minutes after power-on even with no owner, so
      // the dongle went silent to every scan until it was power-cycled or BOOT was held 5 s.
      // Once an owner exists the door is closed as before: a SECOND screen still needs BOOT 5 s.
      // 1.6.13: ...except when we fell back from home WiFi: at a club a fresh scan from ANY screen must not
      // hand the dongle to the first one that asks. BOOT 5 s (or SHARE from an owner) opens it as before.
      if (!g_enroll_open && (_owner_count > 0 || g_fallback_espnow)) return;
      if (!addOwner(p->mac)) { oledStatus("Gotek OMEGA " FW_VERSION,"OWNERS FULL","Hold BOOT 15s","to wipe & re-pair"); return; }
      saveOwners();
      if (_owner_count>0) g_enroll_open = false;   // once a real owner exists, close the door
    }
    memcpy(_wave_mac, p->mac, 6); _paired = true;
    if (_wavePeer) { delete _wavePeer; _wavePeer = nullptr; }
    _wavePeer = new XiaoPeer(_wave_mac, ESPNOW_CHANNEL, WIFI_IF_STA, nullptr);
    if (!_wavePeer->add_peer()) { delete _wavePeer; _wavePeer = nullptr; }
    PktHello reply = {}; reply.type = PKT_PAIR_REPLY;
    WiFi.softAPmacAddress(reply.mac); strncpy(reply.ip, AP_IP, 15); reply.pad[0] = SAVE_PROTO_VER;
    // 1.6.6: who has a disk in me (pad[7] marker 0xA5, [8] loaded, [9..14] screen MAC, [15] len, [16..39] name).
    // 1.6.12: capability - pad[1] = 1 HD-capable (the screen's g_espnow_dongle_board), pad[2] = board (1 SuperMini, 2 Zero), pad[3..6] = max image bytes LE.
    reply.pad[1] = 1; reply.pad[2] = WEBBY_KIND; wrLE32(reply.pad + 3, MAX_FILE_BYTES);
    reply.pad[7] = 0xA5; reply.pad[8] = g_disk_loaded ? 1 : 0; memcpy(reply.pad+9, g_loader_mac, 6);
    { uint8_t L = (uint8_t)strlen(g_loader_name); if (L > 24) L = 24; reply.pad[15] = L; memcpy(reply.pad+16, g_loader_name, L); }
    XiaoPeer* dst = _wavePeer ? _wavePeer : _bcastPeer;
    if (dst == _wavePeer) {   // 1.6.13: the AP password + name for an OWNER screen (unicast only, never in a broadcast):
      // pad[40]=0x5A marker, [41]=password length (0 = default gotek1234), [42..73]=password, [74]=name length, [75..98]=AP name
      size_t pl = g_ap_pass.length(); if (pl > 32) pl = 32; size_t sl = strlen(g_ap_name); if (sl > 24) sl = 24;
      reply.pad[40] = 0x5A; reply.pad[41] = (uint8_t)pl; memcpy(reply.pad+42, g_ap_pass.c_str(), pl);
      reply.pad[74] = (uint8_t)sl; memcpy(reply.pad+75, g_ap_name, sl);
    }
    if (dst) dst->send_pkt((uint8_t*)&reply, sizeof(reply));
    oledStatus("Gotek OMEGA " FW_VERSION, known?"Reconnected":"Owner added", macToStr(_wave_mac), String(_owner_count)+" owner(s)");
    return;
  }
  if (type == PKT_SHARE) {
    // 1.6.6: only an existing owner can open the door, and only for one more screen (the door closes again
    // as soon as that screen pairs - see PAIR_HELLO) or after 2 minutes.
    if (haveSrc && isOwner(src)) {
      g_enroll_open = true; g_enroll_until = millis() + 2UL*60UL*1000UL;
      oledStatus("Gotek OMEGA " FW_VERSION, "Sharing", "2 min to pair", "one more screen");
    }
    return;
  }
  if (type == PKT_UNPAIR) {
    PktHello up = {}; memcpy(&up, data, min((size_t)len, sizeof(up)));
    if (haveSrc) memcpy(up.mac, src, 6);   // 1.6.4: a screen can only unpair ITSELF
    dropOwner(up.mac);   // 1.6.13: shared with REMOVE_OWNER over TCP (1.6.5 rule inside: the last owner out reopens pairing)
    return;
  }
  if (type == PKT_DISK_EJECT) {
    // 1.6.4 (#24): an unclaimed dongle stays open (JFW); once an owner exists, only an owner may eject.
    if (_owner_count > 0 && !(haveSrc && isOwner(src))) return;
    if (g_disk_loaded) { hardDetach(); g_disk_loaded=false; }
    dirtyReset(); ledBlue(false); loaderClear(); keepForget();
    oledStatus("Gotek OMEGA " FW_VERSION, "Ejected", "", "Ready");
    return;
  }
}
static void onNewPeer(const esp_now_recv_info_t* info, const uint8_t* data, int len, void* arg) { queuePacket(data, len, info ? info->src_addr : nullptr); }   // 1.6.4: keep src_addr

// Owner config load (base)
// size-trim: "aa:bb:cc:dd:ee:ff" -> 6 bytes; returns how many fields it read (stops at the first bad one,
// like the sscanf("%hhx:...") it replaces, whose libc scanner cost 8.7 KB of flash).
static int parseMac(const char* s, uint8_t m[6]) {
  int n = 0;
  while (n < 6) {
    char* e; unsigned long v = strtoul(s, &e, 16);
    if (e == s || v > 255) break;
    m[n++] = (uint8_t)v;
    if (*e != ':') break;
    s = e + 1;
  }
  return n;
}

static void loadConfig() {
  if (!LittleFS.begin(true)) return;
  File f = LittleFS.open("/XIAO_CONFIG.TXT", "r"); if (!f) return;
  _owner_count = 0;
  while (f.available()) {
    String line = f.readStringUntil('\n'); line.trim();
    if (line.startsWith("WAVE_MAC=")) {
      uint8_t m[6]={0}; String mac = line.substring(9);
      if (parseMac(mac.c_str(), m) == 6) {   // size-trim: was sscanf, which pulled in 8.7 KB of libc
        bool isZero=true; for(int i=0;i<6;i++) if(m[i]) { isZero=false; break; }
        if (!isZero) addOwner(m);
      }
    }
  }
  f.close();
  _paired = (_owner_count > 0);
  if (_paired) memcpy(_wave_mac, _owners[0], 6);
}

// ============================================================================
// WEBBY: WiFi-mode config (creds + mode) in LittleFS
// ============================================================================
static String g_ssid = "", g_pass = "", g_modeStr = "";   // g_modeStr: "WIFI" or "ESPNOW"
// 1.6.15: the per-dongle MODE. auto = home WiFi with live fallback (default), standalone = own AP + ESP-NOW only,
// link = ESP-NOW to the paired screen, own AP hidden. MODE= in WEBBY.TXT is kept in step (WIFI only for auto) so older firmware still reads it.
static String g_pref = "";
static uint32_t g_fallback_since = 0;      // millis() when the fallback began (0 = not in fallback)
static bool     g_ap_hidden = false;       // the AP as last raised: hidden (link mode, outside an enrol window)
static bool     g_mode_pending = false;    // a new PREF waits for the dongle to go idle (a disk is loaded / saves pending)
#define FALLBACK_LOST_MS 20000UL           // 1.6.15: home link lost this long -> own AP + ESP-NOW, no restart (the RAM disk stays)
static void fixPref(){ if (g_pref != "auto" && g_pref != "standalone" && g_pref != "link") g_pref = (g_modeStr == "WIFI" && g_ssid.length()) ? "auto" : "standalone"; }
static void setPref(const char* p){ g_pref = p; g_modeStr = (g_pref == "auto") ? "WIFI" : "ESPNOW"; }
static String g_devname = "";   // #name: user-set device name (mDNS/hostname-safe), from the portal; empty = the mac-based default
// #name: defined here (before statusJson/handleSaveWifi) so there is NO forward-ref
// -> arduino's ctags prototype generator stays off and can't choke on the raw-string JS.
static String sanitizeName(const String& in){   // -> valid lowercase mDNS label (a-z 0-9 + single hyphens, <=24)
  String o; char last=0;
  for(size_t i=0;i<in.length() && o.length()<24;i++){ char c=in[i];
    if(c>='A'&&c<='Z') c=c-'A'+'a';
    if((c>='a'&&c<='z')||(c>='0'&&c<='9')){ o+=c; last=c; }
    else if(o.length() && last!='-'){ o+='-'; last='-'; } }
  while(o.length() && o[o.length()-1]=='-') o.remove(o.length()-1);
  return o;
}
static String discoName(){
  if(g_devname.length()) return g_devname;   // #name: user-set (sanitized on save) -> beacon roster + slave mDNS
  uint8_t m[6]; WiFi.macAddress(m);
  char b[24]; snprintf(b,sizeof(b),"gotekomega-%02x%02x",m[4],m[5]); return String(b); }
static int    g_webmode = 0;
static bool   g_join_failed = false;   // resolved at boot: 0 = ESPNOW/AP, 1 = WIFI/STA
static uint32_t g_join_retry_ms = 0;   // 1.6.12: when the boot join gave up
#define WIFI_RETRY_MS 180000UL           // 1.6.12: retry the home join (by restart) this often while idle
static String g_loaded_name = "";

// 1.6.13: the owner lock covers the disk path (Mez, 12 Oct 2026, after Kickstart). Until now it only guarded
// ESP-NOW pairing/eject; the disk itself went over the AP (gotek1234 everywhere) + TCP 3333 / the web page,
// so any screen or phone in the hall could fling to any dongle. Scope: ESP-NOW mode only - in home-WiFi
// mode the WiFi access is the lock. The gate is by owner MAC while the AP password is still the default;
// once a custom AP password is set, the password is the gate and these MAC checks are off.
// The owner-MAC gate: only while the AP password is still the default, and not during an enrol window - a BOOT
// hold (2 min) or SHARE from an owner (2 min) opens the whole dongle to anyone for that long, so a phone can
// get on and set the password.
static inline bool lockActive(){ return g_webmode == 0 && _owner_count > 0 && g_ap_pass.length() == 0 && !g_enroll_open; }
// Which station (by MAC) is behind a TCP/HTTP client on our own AP. false = not a station of ours.
static bool apStationMac(const IPAddress& ip, uint8_t out[6]){
  wifi_sta_list_t sl; if (esp_wifi_ap_get_sta_list(&sl) != ESP_OK) return false;
  wifi_sta_mac_ip_list_t il; if (esp_wifi_ap_get_sta_list_with_ip(&sl, &il) != ESP_OK) return false;
  for (int i = 0; i < il.num; i++) { if (IPAddress(il.sta[i].ip.addr) == ip) { memcpy(out, il.sta[i].mac, 6); return true; } }
  return false;
}
// The access point itself refuses strangers while locked. Runs on the network event task: it only READS
// the owner list and deauths; nothing is written here. During an enrol window (BOOT 5 s, SHARE) anyone may
// join, so a phone can reach the setup page.
// (Re)raise the dongle's own AP: GotekOMEGA-XXXX / gotek1234 unless it has its own name / password. Called at
// boot and again from loop() when an owner changed either (after the reply has left): every station drops
// once and reconnects with the new settings - no reboot, the Amiga keeps its disk.
static void applyApConfig(){
  if (g_webmode != 0) return;   // home-WiFi mode has no AP of ours; the settings wait in WEBBY.TXT for the next ESP-NOW boot
  uint8_t apm[6] = {0}; esp_read_mac(apm, ESP_MAC_WIFI_SOFTAP);
  char apid[24]; snprintf(apid, sizeof(apid), "%s-%02X%02X", AP_SSID, apm[4], apm[5]);
  strncpy(g_ap_name, g_ap_ssid.length() ? g_ap_ssid.c_str() : apid, sizeof(g_ap_name)-1); g_ap_name[sizeof(g_ap_name)-1] = 0;
  g_ap_hidden = (g_pref == "link" && !g_enroll_open);   // 1.6.15: link mode hides the AP, except while a BOOT hold / SHARE has pairing open
  WiFi.softAP(g_ap_name, g_ap_pass.length() ? g_ap_pass.c_str() : AP_PASS, ESPNOW_CHANNEL, g_ap_hidden ? 1 : 0);
  Serial.printf("[AP] %s (%s password%s)\n", g_ap_name, g_ap_pass.length() ? "own" : "default", g_ap_hidden ? ", hidden" : "");
}
// Who is on our AP right now (MAC + association id), kept from the connect/disconnect events: the station
// list IDF hands out has no aid, and esp_wifi_deauth_sta() wants one. Written on the event task, read from
// loop() - a spinlock keeps the two apart.
struct ApSta { uint8_t mac[6]; uint16_t aid; };
static ApSta g_ap_sta[10]; static uint8_t g_ap_sta_n = 0;
static portMUX_TYPE g_ap_sta_mux = portMUX_INITIALIZER_UNLOCKED;
static void apStaRemember(const uint8_t* mac, uint16_t aid){
  portENTER_CRITICAL(&g_ap_sta_mux);
  uint8_t i = 0; while (i < g_ap_sta_n && memcmp(g_ap_sta[i].mac, mac, 6)) i++;
  if (i < g_ap_sta_n) g_ap_sta[i].aid = aid;
  else if (g_ap_sta_n < 10) { memcpy(g_ap_sta[g_ap_sta_n].mac, mac, 6); g_ap_sta[g_ap_sta_n].aid = aid; g_ap_sta_n++; }
  portEXIT_CRITICAL(&g_ap_sta_mux);
}
static void apStaForget(const uint8_t* mac){
  portENTER_CRITICAL(&g_ap_sta_mux);
  for (uint8_t i = 0; i < g_ap_sta_n; i++) if (!memcmp(g_ap_sta[i].mac, mac, 6)) { g_ap_sta[i] = g_ap_sta[g_ap_sta_n-1]; g_ap_sta_n--; break; }
  portEXIT_CRITICAL(&g_ap_sta_mux);
}
static void apStationEvent(arduino_event_id_t ev, arduino_event_info_t info){
  if (ev == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED) { apStaForget(info.wifi_ap_stadisconnected.mac); return; }
  if (ev != ARDUINO_EVENT_WIFI_AP_STACONNECTED) return;
  const uint8_t* mac = info.wifi_ap_staconnected.mac;
  apStaRemember(mac, info.wifi_ap_staconnected.aid);
  if (!lockActive() || isOwner(mac)) return;   // (lockActive is false during an enrol window)
  esp_wifi_deauth_sta(info.wifi_ap_staconnected.aid);
  Serial.printf("[LOCK] AP refused %s (not an owner)\n", macToStr(mac).c_str());
}
// The lock can turn on while strangers are already associated: the first screen pairs, an enrol window
// closes, the password goes back to default. Bench 13 Oct: a laptop that joined before the pairing stayed on.
// So loop() sweeps every 2 s; a dropped station comes back through apStationEvent and is refused there.
static void apSweepStrangers(){
  static uint32_t last = 0; if (millis() - last < 2000) return; last = millis();
  if (!lockActive()) return;
  ApSta snap[10]; uint8_t n;
  portENTER_CRITICAL(&g_ap_sta_mux); n = g_ap_sta_n; memcpy(snap, g_ap_sta, sizeof(ApSta) * n); portEXIT_CRITICAL(&g_ap_sta_mux);
  for (uint8_t i = 0; i < n; i++) if (!isOwner(snap[i].mac)) { esp_wifi_deauth_sta(snap[i].aid); Serial.printf("[LOCK] AP dropped %s (not an owner)\n", macToStr(snap[i].mac).c_str()); }
}

static void loadWifiCfg() {
  if (!LittleFS.begin(true)) return;
  File f = LittleFS.open("/WEBBY.TXT", "r"); if (!f) return;
  while (f.available()) {
    String line = f.readStringUntil('\n'); line.trim();
    if      (line.startsWith("SSID=")) g_ssid    = line.substring(5);
    else if (line.startsWith("PASS=")) g_pass    = line.substring(5);
    else if (line.startsWith("MODE=")) g_modeStr = line.substring(5);
    else if (line.startsWith("PREF=")) { g_pref = line.substring(5); g_pref.trim(); }   // 1.6.15
    else if (line.startsWith("NAME=")) g_devname = line.substring(5);
    else if (line.startsWith("APSSID=")) { g_ap_ssid = line.substring(7); g_ap_ssid.trim(); }   // 1.6.13
    else if (line.startsWith("APPASS=")) { g_ap_pass = line.substring(7); g_ap_pass.trim(); }   // 1.6.13
    else if (line.startsWith("KEEP=")) { String v=line.substring(5); v.trim(); v.toUpperCase(); g_keep_on = !(v=="OFF"||v=="0"||v=="NO"); }   // 1.6.16
    else if (line.startsWith("LED="))  { String v=line.substring(4); v.trim(); v.toUpperCase(); g_led_enabled = !(v=="OFF"||v=="0"||v=="NO"); }
  }
  f.close();
}
// 1.6.13: ONE writer for WEBBY.TXT, from the globals, so the AP name/password and the device name survive
// every kind of save (the creds wipe used to drop NAME=).
static void writeWebbyCfg() {
  if (!LittleFS.begin(true)) return;
  File f = LittleFS.open("/WEBBY.TXT", "w"); if (!f) return;
  f.printf("SSID=%s\n", g_ssid.c_str());
  f.printf("PASS=%s\n", g_pass.c_str());
  fixPref();
  f.printf("MODE=%s\n", g_modeStr == "WIFI" ? "WIFI" : "ESPNOW");
  f.printf("PREF=%s\n", g_pref.c_str());   // 1.6.15
  f.printf("NAME=%s\n", g_devname.c_str());   // #name: kept alongside the creds
  f.printf("APSSID=%s\n", g_ap_ssid.c_str());
  f.printf("APPASS=%s\n", g_ap_pass.c_str());
  if (!g_led_enabled) f.printf("LED=OFF\n");   // was read but never written back
  f.printf("KEEP=%s\n", g_keep_on ? "ON" : "OFF");   // 1.6.16
  f.close();
}

// ============================================================================
// KEEP (1.6.16): the loaded DD disk survives a power-off. The Amiga powers the dongle, so the PSRAM disk is gone when it
// is switched off. A 901,120-byte ADF is copied to LittleFS: /LASTDISK.ADF (the bytes) + /LASTDISK.TXT (name, FAT name,
// size, CRC32 - written LAST, it is the commit marker). Only ONE copy fits the 1.4 MB partition, so a save first deletes the
// old copy (meta first) and writes a temp file that is renamed when complete: a power loss mid-save leaves no meta, so a
// half disk is never restored (the CRC is checked on restore as well). The save is done in loop(), one 4 KB chunk per
// pass (a flash write stalls the cache and PSRAM, so keep each stall short and let the web/TCP/ESP-NOW code run between
// chunks), never in the USB callback.
// ============================================================================
#define KEEP_ADF      "/LASTDISK.ADF"
#define KEEP_TMP      "/LASTDISK.TMP"
#define KEEP_META     "/LASTDISK.TXT"
#define KEEP_MTMP     "/LASTDISK.MTM"
#define KEEP_CHUNK    4096
#define KEEP_SPARE    16384            // free space wanted on top of the disk itself
#define KEEP_SETTLE_MS 3000            // quiet time after the last Amiga write before a re-save
static String   g_keep_fat  = "";      // the 8.3 name in the FAT root of the loaded disk (restored with it)
static String   g_kept_name = "";      // display name of the disk on flash ("" = none), for /status
static File     g_keep_f;
static bool     g_keep_busy = false;   // a save is under way
static uint32_t g_keep_off = 0, g_keep_crc = 0;
static uint8_t  g_keep_buf[KEEP_CHUNK];   // the chunk is copied out of PSRAM first, so its CRC is that of the bytes written

static bool keepFs() { static bool ok = false; if (!ok) ok = LittleFS.begin(true); return ok; }
static void keepRm(const char* p) { if (LittleFS.exists(p)) LittleFS.remove(p); }
static void keepRemoveFiles() {   // meta first: from that moment nothing can be restored
  if (!keepFs()) return;
  keepRm(KEEP_META); keepRm(KEEP_MTMP); keepRm(KEEP_ADF); keepRm(KEEP_TMP);
}
static void keepForget() {
  if (g_keep_busy) { g_keep_f.close(); g_keep_busy = false; }
  g_keep_armed = false; g_keep_dirty = false; g_kept_name = "";
  keepRemoveFiles();
}
static String keepClean(String s) { s.replace("\r", " "); s.replace("\n", " "); return s; }
// A disk went in (TCP fling or browser upload; g_image_size and g_loaded_name are set): the old copy is stale now.
static void keepOnInsert(const String& fatName) {
  keepForget();
  g_keep_fat = fatName;
  if (g_image_size != ADF_DEFAULT_SIZE) { Serial.printf("[KEEP] %u bytes is not a DD disk - not kept\n", (unsigned)g_image_size); return; }
  if (!g_keep_on) return;
  g_keep_armed = true; g_keep_dirty = true; g_keep_write_ms = millis();
}
static void keepAbort(const char* why) {
  Serial.printf("[KEEP] save failed: %s - not kept\n", why);
  if (g_keep_busy) { g_keep_f.close(); g_keep_busy = false; }
  keepRemoveFiles(); g_kept_name = ""; g_keep_armed = false; g_keep_dirty = false;
}
static bool keepBegin() {
  g_keep_dirty = false;   // cleared first: an Amiga write during the save sets it again and the next pass saves again
  if (!keepFs()) { keepAbort("LittleFS"); return false; }
  keepRemoveFiles(); g_kept_name = "";
  if (LittleFS.totalBytes() - LittleFS.usedBytes() < (size_t)ADF_DEFAULT_SIZE + KEEP_SPARE) { keepAbort("no room on flash"); return false; }
  g_keep_f = LittleFS.open(KEEP_TMP, "w");
  if (!g_keep_f) { keepAbort("cannot create the temp file"); return false; }
  g_keep_off = 0; g_keep_crc = 0; g_keep_busy = true;
  Serial.printf("[KEEP] saving %s\n", g_loaded_name.c_str());
  return true;
}
static void keepCommit() {
  g_keep_f.close(); g_keep_busy = false;
  if (!LittleFS.rename(KEEP_TMP, KEEP_ADF)) { keepAbort("rename"); return; }
  File m = LittleFS.open(KEEP_MTMP, "w");
  if (!m) { keepAbort("meta"); return; }
  String name = keepClean(g_loaded_name);
  m.printf("NAME=%s\nFAT=%s\nSIZE=%u\nCRC=%08X\n", name.c_str(), g_keep_fat.c_str(), (unsigned)ADF_DEFAULT_SIZE, (unsigned)g_keep_crc);
  m.close();
  if (!LittleFS.rename(KEEP_MTMP, KEEP_META)) { keepAbort("meta rename"); return; }
  g_kept_name = name;
  Serial.printf("[KEEP] saved %s crc %08X%s\n", name.c_str(), (unsigned)g_keep_crc, g_keep_dirty ? " (written to meanwhile, saving again)" : "");
}
static void keepChunk() {   // one 4 KB chunk of the ADF (the data region of the RAM disk) to the temp file
  const uint8_t* src = g_disk + DATA_LBA * SECTOR_SIZE;
  size_t n = min((uint32_t)KEEP_CHUNK, (uint32_t)ADF_DEFAULT_SIZE - g_keep_off);
  memcpy(g_keep_buf, src + g_keep_off, n);
  if (g_keep_f.write(g_keep_buf, n) != n) { keepAbort("flash write"); return; }
  g_keep_crc = crc32sw(g_keep_crc, g_keep_buf, n);
  g_keep_off += n;
  if (g_keep_off >= ADF_DEFAULT_SIZE) keepCommit();
}
static void keepLoop() {   // every loop() pass
  if (!g_keep_armed) return;
  if (!g_disk_loaded) { if (g_keep_busy) keepForget(); return; }
  if (!g_keep_busy) {
    if (!g_keep_dirty || (uint32_t)(millis() - g_keep_write_ms) < KEEP_SETTLE_MS) return;
    if (!keepBegin()) return;
  }
  keepChunk();
}
// setup(): the RAM disk is allocated, USB is not up yet. True when the saved disk is in the RAM disk now.
static bool keepRestore() {
  if (!keepFs()) return false;
  keepRm(KEEP_TMP); keepRm(KEEP_MTMP);   // leftovers of a save that lost power
  if (!g_keep_on) { keepRemoveFiles(); return false; }   // KEEP=OFF: a stale disk must not come back when it is switched on again
  if (!LittleFS.exists(KEEP_META) && !LittleFS.exists(KEEP_ADF)) return false;
  String name, fat; uint32_t size = 0, crc = 0; bool haveCrc = false;
  File m = LittleFS.open(KEEP_META, "r");
  if (m) {
    while (m.available()) {
      String l = m.readStringUntil('\n'); l.trim();
      if      (l.startsWith("NAME=")) name = l.substring(5);
      else if (l.startsWith("FAT="))  fat  = l.substring(4);
      else if (l.startsWith("SIZE=")) size = (uint32_t)strtoul(l.c_str() + 5, nullptr, 10);
      else if (l.startsWith("CRC="))  { crc = (uint32_t)strtoul(l.c_str() + 4, nullptr, 16); haveCrc = true; }
    }
    m.close();
  }
  bool ok = (name.length() && fat.length() && haveCrc && size == ADF_DEFAULT_SIZE);
  if (ok) {
    File f = LittleFS.open(KEEP_ADF, "r");
    ok = f && f.size() == ADF_DEFAULT_SIZE;
    uint8_t* dst = g_disk + DATA_LBA * SECTOR_SIZE; uint32_t got = 0, c = 0;
    while (ok && got < ADF_DEFAULT_SIZE) {
      size_t n = min((uint32_t)KEEP_CHUNK, (uint32_t)ADF_DEFAULT_SIZE - got);
      if (f.read(dst + got, n) != n) { ok = false; break; }
      c = crc32sw(c, dst + got, n); got += n;
    }
    if (f) f.close();
    ok = ok && (c == crc);
  }
  if (!ok) {
    Serial.println("[KEEP] saved disk is not valid - deleted, starting empty");
    keepRemoveFiles();
    build_volume("DISK.ADF", ADF_DEFAULT_SIZE);   // the data region may hold half a disk
    return false;
  }
  build_volume_ex(fat.c_str(), ADF_DEFAULT_SIZE, false);   // the data is in place; the FAT/root go over it, as for any insert
  g_image_size = ADF_DEFAULT_SIZE; g_load_id++; dirtyReset();
  g_loaded_name = name; g_keep_fat = fat; g_kept_name = name;
  g_keep_armed = true; g_keep_dirty = false;
  Serial.printf("[KEEP] restored %s\n", name.c_str());
  return true;
}
static void saveWifiCfg(const String& ssid, const String& pass) { g_ssid = ssid; g_pass = pass; setPref("auto"); writeWebbyCfg(); }
static void setModeEspnow() { setPref("standalone"); writeWebbyCfg(); }   // keep any saved SSID/PASS, just flip the mode
// WEBBY: full wipe of the saved home-Wi-Fi credentials + force ESP-NOW. Used by the
// long BOOT-hold; the plain flip (setModeEspnow) keeps SSID/PASS for a one-tap rejoin.
static void wipeWifiCreds() { g_ssid = ""; g_pass = ""; setPref("standalone"); writeWebbyCfg(); }   // 1.6.13: the AP name/password and the device name stay

//  base TCP save/eject/status handlers (unchanged) 
static WiFiServer _tcpServer(TCP_PORT);
static WiFiUDP    _disco;                // FLEET: discovery beacon socket
static uint32_t   g_next_alive_ms = 0;   // FLEET: next "I'm alive" broadcast
static inline void wrLE32(uint8_t*p,uint32_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);p[2]=(uint8_t)(v>>16);p[3]=(uint8_t)(v>>24);}
static inline void wrLE16(uint8_t*p,uint16_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static void doEject(WiFiClient& client, bool force){
  if (!force && g_dirty_count > 0) { client.write((uint8_t)0x02); client.flush(); return; }
  if (g_disk_loaded) { hardDetach(); g_disk_loaded = false; }
  dirtyReset(); g_loaded_name=""; ledBlue(false); loaderClear(); keepForget();
  oledStatus("Gotek OMEGA " FW_VERSION, "Ejected (app)", "", "Ready");
  client.write((uint8_t)0x01); client.flush();
}
static void doGetStatus(WiFiClient& client){
  uint8_t r[21]; r[0]='S'; r[1]='T'; r[2]=SAVE_PROTO_VER;
  wrLE32(r+3,g_load_id); wrLE16(r+7,g_dirty_count);
  wrLE32(r+9,g_last_write_ms?(millis()-g_last_write_ms):0xFFFFFFFFUL);
  wrLE32(r+13,g_total_writes); wrLE32(r+17,g_image_size);
  client.write(r,21); client.flush();
}
static void doGetSave(WiFiClient& client){
  uint32_t imgSecs=(g_image_size+SECTOR_SIZE-1)/SECTOR_SIZE; if(imgSecs>IMG_MAX_SECTORS)imgSecs=IMG_MAX_SECTORS;
  uint16_t mapLen=(uint16_t)((imgSecs+7)/8);
  memcpy(g_snap,g_dirty,mapLen);
  uint8_t hdr[14]; hdr[0]='S';hdr[1]='V';hdr[2]='1';hdr[3]=0;
  wrLE32(hdr+4,g_load_id); wrLE32(hdr+8,g_image_size); wrLE16(hdr+12,mapLen);
  client.write(hdr,14);
  uint32_t crc=crc32sw(0,g_snap,mapLen);
  client.write(g_snap,mapLen);
  uint32_t sent=0;
  for(uint32_t i=0;i<imgSecs;i++){ if(!dGet(g_snap,i))continue; uint8_t* sec=g_disk+(DATA_LBA+i)*SECTOR_SIZE; client.write(sec,SECTOR_SIZE); crc=crc32sw(crc,sec,SECTOR_SIZE); sent++; oledProgress(sent,g_dirty_count); }
  uint8_t cb[4]; wrLE32(cb,crc); client.write(cb,4); client.flush();
  uint32_t t0=millis(); while(!client.available()&&millis()-t0<10000)delay(5);
  bool ok=(client.available()&&client.read()==0x01);
  if(ok){ portENTER_CRITICAL(&g_dirtyMux); for(uint32_t i=0;i<imgSecs;i++) if(dGet(g_snap,i)&&dGet(g_dirty,i)){dClr(g_dirty,i);if(g_dirty_count)g_dirty_count=g_dirty_count-1;} portEXIT_CRITICAL(&g_dirtyMux); g_next_beacon_ms=0; if(g_dirty_count==0) setLeds(false,g_disk_loaded); }
}
static void sendDirtyBeacon(){
  PktDirty pkt={}; pkt.type=PKT_XIAO_DIRTY; pkt.load_id=g_load_id; pkt.dirty_count=g_dirty_count;
  pkt.image_size=g_image_size; pkt.age_ms=g_last_write_ms?(millis()-g_last_write_ms):0; pkt.flags=0;
  XiaoPeer* dst=_wavePeer?_wavePeer:_bcastPeer; if(dst)dst->send_pkt((uint8_t*)&pkt,sizeof(pkt));
}
static void sendStatusBeacon(){
  if(!_wavePeer)return;
  PktStatus pkt={}; pkt.type=PKT_XIAO_STATUS; pkt.loaded=g_disk_loaded?1:0; pkt.load_id=g_load_id; pkt.image_size=g_image_size;
  _wavePeer->send_pkt((uint8_t*)&pkt,sizeof(pkt));
}

// 1.6.12: a transfer that fails after the old disk was detached must leave the dongle
// cleanly EMPTY: no stale load_id (the screen would fetch "saves" from a wiped image),
// no stale dirty map (LED amber, EJECT refused), no old name on the page.
static void markDiskEmpty(const char* why) {
  if (g_disk_loaded) { hardDetach(); g_disk_loaded = false; }
  dirtyReset(); g_loaded_name = ""; g_image_size = 0; g_load_id++; g_next_name = "";
  loaderClear(); ledBlue(false); g_next_status_ms = 0; keepForget();
  Serial.printf("[DISK] empty: %s\n", why);
}
// 1.6.13: the owner-only commands. ESP-NOW mode, over our own AP, from a station whose MAC is an owner -
// over the home LAN they answer 0x05 (there the fleet contract rules).
static bool tcpOwnerMac(WiFiClient& c, uint8_t out[6]){ return g_webmode == 0 && apStationMac(c.remoteIP(), out) && isOwner(out); }
static bool tcpOwnerOk(WiFiClient& c){ uint8_t m[6]; return tcpOwnerMac(c, m); }
static int  tcpReadLen(WiFiClient& c){ uint32_t t = millis(); while (c.available() < 1 && c.connected() && millis()-t < 2000) delay(1); return c.available() >= 1 ? c.read() : -1; }
// exactly len bytes into buf (at most cap kept, NUL-terminated); -1 = short read
static int  tcpReadBytes(WiFiClient& c, char* buf, int len, int cap){
  if (len < 0) return -1; int got = 0; uint32_t t = millis();
  while (got < len && millis()-t < 2000) { if (!c.connected()) break; int ch = c.read(); if (ch < 0) { delay(1); continue; } if (got < cap) buf[got] = (char)ch; got++; t = millis(); }
  buf[got < cap ? got : cap] = 0; return got == len ? got : -1;
}
static bool asciiPrintable(const String& v){ for (unsigned i = 0; i < v.length(); i++) { char ch = v[i]; if (ch < 0x20 || ch > 0x7E) return false; } return true; }
static void handleTCPClient(WiFiClient& client) {
  if (lockActive()) {   // 1.6.13: a locked dongle talks on 3333 to owner stations only - 0x05 = reject (fleet contract)
    uint8_t m[6]; bool known = apStationMac(client.remoteIP(), m);
    if (!known || !isOwner(m)) {
      Serial.printf("[LOCK] TCP refused %s (%s)\n", client.remoteIP().toString().c_str(), known ? macToStr(m).c_str() : "not a station of ours");
      // Take the client's bytes first: closing with unread data makes lwIP send RST, and Windows throws the 0x05 away with it.
      uint32_t tw = millis(); while (!client.available() && millis()-tw < 200) delay(5);
      while (client.available()) client.read();
      client.write((uint8_t)0x05); client.flush(); delay(50); client.stop(); return;
    }
  }
  oledStatus("Receiving...", "TCP connected", "", "");
  uint32_t t0 = millis();
  while (client.available() < 4 && millis()-t0 < 5000) delay(1);
  if (client.available() < 4) { client.write((uint8_t)0x00); return; }
  uint8_t hdr[4]; client.read(hdr, 4);
  uint32_t size = ((uint32_t)hdr[0]<<24)|((uint32_t)hdr[1]<<16)|((uint32_t)hdr[2]<<8)|(uint32_t)hdr[3];
  if (size == TCP_CMD_ESCAPE) {
    t0 = millis(); while (client.available() < 1 && millis()-t0 < 3000) delay(1);
    if (!client.available()) { client.write((uint8_t)0x00); return; }
    uint8_t cmd = client.read();
    if      (cmd == CMD_GET_SAVE)    doGetSave(client);
    else if (cmd == CMD_GET_STATUS)  doGetStatus(client);
    else if (cmd == CMD_EJECT)       doEject(client,false);
    else if (cmd == CMD_EJECT_FORCE) doEject(client,true);
    else if (cmd == CMD_CLAIM) {      // 1.6.6: mac[6] + flags + len + name. Reply 0x01 go ahead / 0x03 in use / 0x02 unsaved saves
      uint8_t in[8]; int got=0; uint32_t tb=millis();
      while(got<8 && millis()-tb<2000){ if(!client.connected())break; int c=client.read(); if(c<0){delay(1);continue;} in[got++]=(uint8_t)c; }
      if (got<8) { client.write((uint8_t)0x00); return; }
      int len = in[7] > 24 ? 24 : in[7]; char nb[25]; int ng=0; tb=millis();
      while(ng<in[7] && millis()-tb<2000){ if(!client.connected())break; int c=client.read(); if(c<0){delay(1);continue;} if(ng<len)nb[ng]=(char)c; ng++; }
      nb[ng<len?ng:len]=0;
      static const uint8_t Z6[6]={0,0,0,0,0,0};
      bool force   = (in[6] & 1) != 0;
      bool other   = g_disk_loaded && memcmp(g_loader_mac, in, 6) != 0;
      bool unknown = memcmp(g_loader_mac, Z6, 6) == 0;
      // Refuse (unless forced) when another screen's disk is in, or anyone's unsaved saves are waiting.
      uint8_t verdict = 0x01;
      if (other && !force) { if (g_dirty_count > 0) verdict = 0x02; else if (!unknown) verdict = 0x03; }
      if (verdict != 0x01) {
        const char* who = g_loader_name[0] ? g_loader_name : "another screen";
        uint8_t wl = (uint8_t)strlen(who); if (wl > 24) wl = 24;
        client.write(verdict); client.write(wl); client.write((const uint8_t*)who, wl);
        return;
      }
      memcpy(g_claim_mac, in, 6); memcpy(g_claim_name, nb, 25); g_claim_pending = true; g_claim_ms = millis();
      client.write((uint8_t)0x01);
    }
    else if (cmd == CMD_SET_NAME) {   // #24: 1-byte length + name bytes -> g_next_name
      uint32_t tn=millis(); while(client.available()<1 && millis()-tn<2000){ if(!client.connected())break; delay(1); }
      int len = client.available()>=1 ? client.read() : 0;
      char nb[129]; int got=0; uint32_t tb=millis();
      while(got<len && millis()-tb<2000){ if(!client.connected())break; int c=client.read(); if(c<0){delay(1);continue;} if(got<128)nb[got]=(char)c; got++; tb=millis(); }
      nb[got<128?got:128]=0; g_next_name=String(nb);
      client.write((uint8_t)0x01);
    }
    else if (cmd == CMD_SET_SSID || cmd == CMD_SET_APPASS) {   // 1.6.13: owner-only; len(1) + bytes
      if (!tcpOwnerOk(client)) { client.write((uint8_t)0x05); return; }
      int len = tcpReadLen(client); char nb[33]; if (tcpReadBytes(client, nb, len, 32) < 0) { client.write((uint8_t)0x00); return; }
      String v(nb);
      bool ok = (len == 0) || (asciiPrintable(v) && (cmd == CMD_SET_SSID ? (len <= 24 && v[0] != ' ' && v[len-1] != ' ') : (len >= 8 && len <= 32)));
      if (!ok) { client.write((uint8_t)0x00); return; }
      if (cmd == CMD_SET_SSID) g_ap_ssid = v; else g_ap_pass = v;
      writeWebbyCfg(); client.write((uint8_t)0x01); client.flush();
      g_ap_reapply_ms = millis() + 300;   // once the reply has left: every station drops and rejoins with the new settings
      Serial.printf("[LOCK] AP %s %s by %s\n", cmd == CMD_SET_SSID ? "name" : "password", len ? "set" : "back to default", client.remoteIP().toString().c_str());
    }
    else if (cmd == CMD_LIST_OWNERS) {   // 1.6.13: owner-only -> 0x01, n, n x (mac[6], flags: bit0 = that is you)
      uint8_t me[6]; if (!tcpOwnerMac(client, me)) { client.write((uint8_t)0x05); return; }
      uint8_t r[2 + MAX_OWNERS*7]; r[0] = 0x01; r[1] = _owner_count; int n = 2;
      for (int i = 0; i < _owner_count; i++) { memcpy(r+n, _owners[i], 6); r[n+6] = memcmp(_owners[i], me, 6) == 0 ? 1 : 0; n += 7; }
      client.write(r, n); client.flush();
    }
    else if (cmd == CMD_REMOVE_OWNER) {   // 1.6.13: owner-only; mac[6] -> 0x01 removed / 0x00 unknown
      if (!tcpOwnerOk(client)) { client.write((uint8_t)0x05); return; }
      char m[7]; if (tcpReadBytes(client, m, 6, 6) != 6) { client.write((uint8_t)0x00); return; }
      client.write((uint8_t)(dropOwner((const uint8_t*)m) ? 0x01 : 0x00)); client.flush();
    }
    else client.write((uint8_t)0x00);
    return;
  }
  if (size == 0 || size > MAX_FILE_BYTES) { client.write((uint8_t)0x00); return; }
  // Wireless DSK fix (1.6.3): name the FAT12 root with the flung disk's REAL
  // extension so FlashFloppy detects the format. The panel sends the real
  // filename+ext via CMD_SET_NAME immediately before the fling; absent that
  // (older panel), fall back to the historic DISK.ADF.
  String fatName = g_next_name.length() ? to83keepext(g_next_name) : String("DISK.ADF");
  // 1.6.4 (#24): if a disk is already attached, detach FIRST - otherwise the host stays
  // mounted on a volume we are rewriting underneath it for the whole transfer.
  // (The browser-upload path already did this; the TCP path now matches.)
  // 1.6.12: nothing is touched until the first payload bytes are here. A header with no
  // body (port scan, a screen that gives up) used to detach the Amiga's disk, zero the
  // whole ramdisk and block loop() for 30 s. The FAT/root metadata is laid down at the
  // END (as the browser upload path does), so only the data region is streamed into.
  uint8_t* dst = g_disk + DATA_LBA * SECTOR_SIZE;
  uint32_t received = 0; const size_t BUF = 4096;
  uint8_t* buf = (uint8_t*)malloc(BUF); if (!buf) { client.write((uint8_t)0x00); return; }
  t0 = millis();
  while (client.available() <= 0 && client.connected() && millis()-t0 < 5000) delay(1);
  if (client.available() <= 0) { free(buf); client.write((uint8_t)0x00); client.stop(); oledStatus("No data", "", "", "disk untouched"); return; }
  if (g_disk_loaded) { hardDetach(); g_disk_loaded = false; }
  keepForget();   // 1.6.16: the data region is about to change; a failed fling leaves the dongle empty
  t0 = millis();
  while (received < size && millis()-t0 < 30000) {   // 30s = max STALL (no progress), not total  a slow-but-steady fling completes; t0 resets on every read below
    if (!client.connected()) break;
    int avail = client.available(); if (avail <= 0) { delay(1); continue; }
    size_t toRead = min((size_t)avail, min(BUF, (size_t)(size-received)));
    int rd = client.read(buf, toRead);
    if (rd > 0) { memcpy(dst + received, buf, rd); received += rd; oledProgress(received, size); t0 = millis(); }
  }
  free(buf);
  if (received == size) {
    build_volume_ex(fatName.c_str(), size, false);   // 1.6.12: metadata last, the data is already in place
    g_load_id++; g_image_size = size; dirtyReset();
    { String pretty = g_next_name.length() ? g_next_name : String("DISK.ADF");   // #24/1.6.3: pretty display name (extension stripped)
      int d = pretty.lastIndexOf('.'); if (d > 0) pretty = pretty.substring(0, d);
      g_loaded_name = pretty; }
    g_next_name = "";   // consume it  the next fling must set its own name
    uint8_t ack[5]; ack[0]=0x01; wrLE32(ack+1,g_load_id); client.write(ack,5); client.flush(); delay(100); client.stop();
    if (g_disk_loaded) hardDetach(); hardAttach(); g_disk_loaded = true; g_next_status_ms = 0; ledBlue(true); ledActivity();
    keepOnInsert(fatName);   // 1.6.16: a DD disk is kept on flash
    // 1.6.6: remember which screen sent it; if that screen is an owner, its save reports go to it from now on
    if (g_claim_pending && millis() - g_claim_ms < 20000) {
      memcpy(g_loader_mac, g_claim_mac, 6); memcpy(g_loader_name, g_claim_name, 25); g_claim_pending = false;
      if (isOwner(g_loader_mac) && memcmp(_wave_mac, g_loader_mac, 6) != 0) {
        memcpy(_wave_mac, g_loader_mac, 6); _paired = true;
        if (_wavePeer) { delete _wavePeer; _wavePeer = nullptr; }
        _wavePeer = new XiaoPeer(_wave_mac, ESPNOW_CHANNEL, WIFI_IF_STA, nullptr);
        if (!_wavePeer->add_peer()) { delete _wavePeer; _wavePeer = nullptr; }
      }
    } else loaderClear();   // an older screen (no claim): unknown
    g_claim_pending = false;
    oledStatus("LOADED!", "", "USB: attached", "Gotek ready");
    sendSimple(PKT_XIAO_DONE);
  } else {
    client.write((uint8_t)0x00); client.flush(); delay(100); client.stop();
    markDiskEmpty(received ? "fling stalled or dropped" : "fling: no data");
    oledStatus("TRANSFER ERROR", "", "dongle is empty", "send again"); sendSimple(PKT_XIAO_ERROR);
  }
}

// ============================================================================
// WEBBY: the web front end
// ============================================================================
static WebServer  server(80);
static DNSServer  dnsServer;
static bool       g_dns_up = false;

// upload streaming state
static uint32_t g_up_recv = 0;
static bool     g_up_overflow = false;
static String   g_up_name = "";
static bool     g_up_refused = false;    // 1.6.13: this upload comes from a station that may not load a disk
static bool     g_ota_refused = false;   // 1.6.13: same for a firmware upload
// 1.6.13: the mutating web routes of a locked dongle are for owner stations only (read-only routes stay
// open, so a page that got through before the lock closed shows "locked" instead of going blank).
static bool webOwnerOk(){
  if (!lockActive()) return true;
  uint8_t m[6]; if (apStationMac(server.client().remoteIP(), m) && isOwner(m)) return true;
  Serial.printf("[LOCK] web refused %s %s\n", server.client().remoteIP().toString().c_str(), server.uri().c_str());
  return false;
}
static void webRefuse(){ server.send(403, "application/json", "{\"ok\":false,\"error\":\"locked\",\"err\":\"locked - this dongle belongs to another screen; pair this one or hold BOOT 5 s\"}"); }

static String jsonEsc(const String& s){
  String o; for(size_t i=0;i<s.length();i++){ char c=s[i]; if(c=='"'||c=='\\'){o+='\\';o+=c;} else if(c>=32) o+=c; } return o;
}
// 1.6.15: the mode fields of /api/status and /api/system/info (trailing comma: they sit mid-object)
static String modeFields(){
  String j = "\"mode_pref\":\""; j += g_pref; j += "\",\"mode_now\":\""; j += (g_webmode==1 ? "wifi" : "espnow");
  j += "\",\"mode_pending\":"; j += (g_mode_pending ? "true" : "false");
  j += ",\"fallback\":"; j += (g_fallback_espnow && g_webmode==0 ? "true" : "false");
  j += ",\"fallback_s\":"; j += String((g_fallback_espnow && g_webmode==0 && g_fallback_since) ? (unsigned)((millis()-g_fallback_since)/1000) : 0u);
  j += ",";
  return j;
}
static String statusJson(){
  String ip = (g_webmode==1) ? WiFi.localIP().toString() : String(AP_IP);
  String s = "{";
  s += "\"fw\":\""; s += FW_VERSION; s += "\",";
  s += "\"board\":\""; s += WEBBY_BOARD; s += "\",\"board_id\":"; s += String(WEBBY_KIND); s += ",";   // OTA guard: what kind of dongle this is
  s += modeFields();
  s += "\"loaded\":"; s += (g_disk_loaded?"true":"false");
  s += ",\"name\":\""; s += jsonEsc(g_loaded_name); s += "\"";
  s += ",\"size\":"; s += String(g_image_size);
  s += ",\"mode\":\""; s += (g_webmode==1 ? "wifi" : "espnow"); s += "\"";
  s += ",\"ssid\":\""; s += jsonEsc(g_ssid); s += "\"";
  s += ",\"devname\":\""; s += jsonEsc(discoName()); s += "\"";   // #name: current device name (custom or mac-based) for portal pre-fill + the fleet
  { uint8_t am[6] = {0}; esp_read_mac(am, ESP_MAC_WIFI_SOFTAP); char ab[20]; snprintf(ab, sizeof(ab), "%02x:%02x:%02x:%02x:%02x:%02x", am[0],am[1],am[2],am[3],am[4],am[5]); s += ",\"ap_mac\":\""; s += ab; s += "\""; }   // 1.6.11: the MAC a paired screen knows (PKT_PAIR_REPLY), so it can tell this dongle exactly on home Wi-Fi (#110)
  s += ","; s += keepFields();   // 1.6.16
  s += ",\"join_failed\":"; s += (g_join_failed ? "true" : "false");
  s += ",\"locked\":"; s += (_owner_count > 0 ? "true" : "false");   // 1.6.13: the dongle has owners
  s += ",\"owners\":"; s += String((unsigned)_owner_count);
  s += ",\"rssi\":"; s += String((g_webmode==1 && WiFi.status()==WL_CONNECTED) ? WiFi.RSSI() : 0);   // 1.6.12: link margin to the router - slow or stalling flings are a weak link, not the code
  s += ",\"ip\":\""; s += ip; s += "\"";
  s += ",\"heap\":"; s += String((unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));   // HD test
  s += ",\"psram\":"; s += String((unsigned)ESP.getFreePsram());
  s += ",\"disk\":"; s += String((unsigned)((uint32_t)TOTAL_SECTORS*SECTOR_SIZE));
  s += ",\"max\":"; s += String((unsigned)MAX_FILE_BYTES);   // 1.6.9: biggest image the page may send
  s += ",\"ap\":\""; s += jsonEsc(String(g_ap_name)); s += "\"";   // 1.6.9: real AP name for the page
  s += ",\"ap_custom_pass\":"; s += (g_ap_pass.length() ? "true" : "false");   // 1.6.13: whether it has its own password - never the password itself
  s += "}";
  return s;
}

// Finalize a browser upload: lay metadata over the streamed data, re-insert.
static void webFinishLoad(){
  uint32_t size = g_up_recv;
  loaderClear(); strcpy(g_loader_name, "web page");   // 1.6.6: loaded from the browser, not a screen
  build_volume_ex(to83keepext(g_up_name).c_str(), size, false);   // #24/1.6.3: 8.3-mangle keeping the real extension so FF detects DSK/ADF/etc; full name kept in g_loaded_name (below)
  g_image_size = size; g_load_id++; dirtyReset();
  if (g_disk_loaded) hardDetach();
  hardAttach(); g_disk_loaded = true; g_next_status_ms = 0; ledBlue(true); ledActivity();
  keepOnInsert(to83keepext(g_up_name));   // 1.6.16: a DD disk is kept on flash
  oledStatus("LOADED!", "", "USB: attached", "Gotek ready");
  sendSimple(PKT_XIAO_DONE);   // harmless if no ESP-NOW peer
}
static void handleUpload(){
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    g_up_recv = 0; g_up_overflow = false;
    g_up_refused = !webOwnerOk();   // 1.6.13: decided once, before any byte can touch the disk
    g_up_name = up.filename; if (g_up_name.length()==0) g_up_name = "DISK.ADF";
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (g_up_refused) return;   // 1.6.13: swallow the body, the disk stays as it is
    // 1.6.12: detach on the FIRST data chunk, not at START - an upload that dies before any
    // data (or a 0-byte file) leaves the Amiga's disk alone
    if (g_up_recv == 0 && up.currentSize > 0) { keepForget(); if (g_disk_loaded) { hardDetach(); g_disk_loaded = false; ledBlue(false); } }   // 1.6.16: keepForget too - the data region is about to change
    if (!g_up_overflow && g_up_recv + up.currentSize <= MAX_FILE_BYTES) {
      memcpy(g_disk + DATA_LBA*SECTOR_SIZE + g_up_recv, up.buf, up.currentSize);
      g_up_recv += up.currentSize;
    } else { g_up_overflow = true; }
  } else if (up.status == UPLOAD_FILE_END) {
    // finalized by the POST responder below
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (g_up_recv > 0) markDiskEmpty("browser upload aborted");   // 1.6.12: the data region is half new, half old
    g_up_recv = 0; g_up_overflow = false;
  }
}
static void handleUploadDone(){
  if (g_up_refused) { g_up_refused = false; g_up_recv = 0; webRefuse(); return; }   // 1.6.13
  if (g_up_overflow) { markDiskEmpty("browser upload too big"); server.send(413,"application/json","{\"ok\":false,\"err\":\"image too big - this dongle holds up to 1.75 MB\"}"); return; }
  if (g_up_recv == 0) { server.send(400,"application/json","{\"ok\":false,\"err\":\"empty upload\"}"); return; }
  g_loaded_name = g_up_name;
  webFinishLoad();
  server.send(200,"application/json", statusJson());
}
static void handleEjectWeb(){
  if (!webOwnerOk()) { webRefuse(); return; }   // 1.6.13
  if (g_disk_loaded) { hardDetach(); g_disk_loaded = false; }
  dirtyReset(); g_loaded_name=""; ledBlue(false); loaderClear(); keepForget();
  oledStatus("Gotek OMEGA " FW_VERSION, "Ejected (web)", "", "Ready");
  server.send(200,"application/json", statusJson());
}
// 1.6.13: the dongle's own AP name/password from its page (Wi-Fi tab). Gated like every other change: owners
// while the password is default, and once a password is set whoever is on the AP knows it. The password
// never comes back out; the page only learns whether a custom one is set.
static void apiApSave(){
  if (!webOwnerOk()) { webRefuse(); return; }
  bool any = false;
  if (server.hasArg("ssid")) { String v = server.arg("ssid"); v.trim(); if (v.length() > 24 || !asciiPrintable(v)) { server.send(400,"application/json","{\"ok\":false,\"err\":\"name: up to 24 plain characters\"}"); return; } g_ap_ssid = v; any = true; }
  if (server.hasArg("pass")) { String v = server.arg("pass"); if (v.length() && (v.length() < 8 || v.length() > 32 || !asciiPrintable(v))) { server.send(400,"application/json","{\"ok\":false,\"err\":\"password: 8 to 32 plain characters\"}"); return; } g_ap_pass = v; any = true; }
  if (!any) { server.send(400,"application/json","{\"ok\":false,\"err\":\"nothing to save\"}"); return; }
  writeWebbyCfg();
  { uint8_t apm[6] = {0}; esp_read_mac(apm, ESP_MAC_WIFI_SOFTAP); char apid[24]; snprintf(apid, sizeof(apid), "%s-%02X%02X", AP_SSID, apm[4], apm[5]);
    String j = "{\"ok\":true,\"ap\":\""; j += jsonEsc(g_ap_ssid.length() ? g_ap_ssid : String(apid)); j += "\",\"custom_pass\":"; j += (g_ap_pass.length() ? "true" : "false"); j += "}";
    server.send(200,"application/json", j); }
  g_ap_reapply_ms = millis() + 400;
  Serial.printf("[LOCK] AP settings from the page (%s)\n", server.client().remoteIP().toString().c_str());
}
static void handleScan(){
  // A scan needs the STA interface. In ESP-NOW/AP-only mode there is no
  // STA, so scanNetworks returns -2 and the portal shows "scan failed" 
  // exactly what a user hits on a fresh dongle. Add STA for the scan.
  wifi_mode_t pm = WiFi.getMode();
  if (!(pm & WIFI_MODE_STA)) WiFi.mode((wifi_mode_t)(pm | WIFI_MODE_STA));
  int n = WiFi.scanNetworks(false, true, false, 200);
  String jj = "{\"networks\":[";
  for (int i = 0; i < n && i < 30; i++) {
    if (i) jj += ",";
    jj += "{\"ssid\":\""; jj += jsonEsc(WiFi.SSID(i));
    jj += "\",\"rssi\":"; jj += String(WiFi.RSSI(i));
    const char* enc = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "false" : "true");
    jj += ",\"enc\":"; jj += enc; jj += ",\"encrypted\":"; jj += enc;   // 1.6.12: "encrypted" is what the shared page reads
    jj += "}";
    yield();
  }
  jj += "]}";
  WiFi.scanDelete();
  server.send(200, "application/json", jj);
}

static void handleSaveWifi(){
  if (!webOwnerOk()) { webRefuse(); return; }   // 1.6.13
  String ssid = server.arg("ssid"); String pass = server.arg("pass");
  if (ssid.length()==0) { server.send(400,"application/json","{\"ok\":false,\"err\":\"no SSID\"}"); return; }
  if (server.hasArg("name")) g_devname = sanitizeName(server.arg("name"));   // #name: set at first setup so it joins already-named (no default-name clash)
  saveWifiCfg(ssid, pass);
  bool saved = false;
  if (LittleFS.begin(true)) { File rf = LittleFS.open("/WEBBY.TXT","r"); if (rf) { String want = "SSID=" + ssid; while (rf.available()) { String l = rf.readStringUntil('\n'); l.trim(); if (l == want) { saved = true; break; } } rf.close(); } }
  server.send(200,"application/json", String("{\"ok\":true,\"saved\":") + (saved?"true":"false") + "}");
  if (saved) { delay(500); ESP.restart(); }
}
static void handleEspnowWeb(){
  if (!webOwnerOk()) { webRefuse(); return; }   // 1.6.13
  setModeEspnow();
  server.send(200,"application/json","{\"ok\":true}");
  delay(400); ESP.restart();
}
// 1.6.15: GET = the mode fields; POST mode=auto|standalone|link (owner-gated). A change is written at once and applied by a
// restart - at once when the dongle is idle, otherwise when the disk is ejected (the RAM disk lives in PSRAM and a restart loses it).
static void apiModeGet(){
  server.send(200, "application/json", String("{\"ok\":true,") + modeFields() + "\"ssid_saved\":" + (g_ssid.length() ? "true" : "false") + "}");
}
static void apiModeSet(){
  if (!webOwnerOk()) { webRefuse(); return; }
  String m = server.arg("mode"); m.trim(); m.toLowerCase();
  if (m != "auto" && m != "standalone" && m != "link") { server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad_mode\",\"err\":\"mode must be auto, standalone or link\"}"); return; }
  if (m == "auto" && g_ssid.length() == 0) { server.send(400, "application/json", "{\"ok\":false,\"error\":\"no_ssid\",\"err\":\"auto needs a saved home WiFi: set the SSID first\"}"); return; }
  if (m == g_pref) { server.send(200, "application/json", String("{\"ok\":true,\"mode\":\"") + m + "\",\"applies\":\"now\",\"changed\":false}"); return; }
  setPref(m.c_str()); writeWebbyCfg();
  bool busy = g_disk_loaded || g_dirty_count > 0;
  server.send(200, "application/json", String("{\"ok\":true,\"mode\":\"") + m + "\",\"applies\":\"" + (busy ? "after_eject" : "now") + "\",\"changed\":true}");
  if (busy) g_mode_pending = true; else { delay(400); ESP.restart(); }
}

static String keepFields() { return String("\"keep\":") + (g_keep_on ? "true" : "false") + ",\"kept\":\"" + jsonEsc(g_kept_name) + "\""; }
// POST keep=on|off (owner-gated, like /api/mode). Off forgets the copy on flash at once; on saves the disk that is in now.
static void apiKeepGet() { server.send(200, "application/json", String("{\"ok\":true,") + keepFields() + ",\"saving\":" + (g_keep_busy ? "true" : "false") + "}"); }
static void apiKeepSet() {
  if (!webOwnerOk()) { webRefuse(); return; }
  String v = server.arg("keep"); v.trim(); v.toLowerCase();
  if (v != "on" && v != "off" && v != "1" && v != "0" && v != "true" && v != "false") { server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad_keep\",\"err\":\"keep must be on or off\"}"); return; }
  bool on = (v == "on" || v == "1" || v == "true");
  if (on != g_keep_on) {
    g_keep_on = on; writeWebbyCfg();
    if (!on) keepForget();
    else if (g_disk_loaded && g_image_size == ADF_DEFAULT_SIZE) { g_keep_armed = true; g_keep_dirty = true; g_keep_write_ms = millis(); }
  }
  apiKeepGet();
}

// The page (self-contained; talks to the real endpoints above)
// size-trim: the dongle's own page lives in dongle_page.html; make_dongle_page.py stores it gzipped in
// dongle_page.h (dongle_page_gz). The footer version is filled in from /status by the page itself.
#include "dongle_page.h"

//  PANEL: Dimmy shared-UI adapter 
// Serves webui.h (his single-page app) and answers the /api/* calls its
// card-less "has_sd:false" dongle surface makes, mapped onto our Webby state.
// This is a thin shim  NOT web_panel.h  so the JC-only globals stay out.
static String g_active_theme = "OMEGA_DARK";  // PANEL: which theme the gallery has activated
static void saveTheme(const String& t){
  if(!LittleFS.begin(true)) return;
  File f=LittleFS.open("/THEME.TXT","w"); if(!f) return;
  f.print(t); f.close();
}
static void loadTheme(){
  if(!LittleFS.begin(true)) return;
  File f=LittleFS.open("/THEME.TXT","r"); if(!f) return;
  String t=f.readStringUntil('\n'); t.trim(); f.close();
  if(t.length()) g_active_theme=t;
}
// UI unity: the dongle's skin, its eleven colours only (skin_tokens.h), in /SKIN.JSON as {"name":...,"tokens":{...}};
// NEO when the file or a token is missing. GET /api/skin is open; POST /api/skin (that JSON, up to 1 KB) and
// POST /api/skin/reset are owner-gated like every other change.
static skin::Tokens g_skin = skin::neo();
static String g_skin_name = "NEO";
static bool saveSkin(const String& name, const skin::Tokens& t){
  char tok[320]; skin::to_json(t, tok, sizeof tok);
  if(!LittleFS.begin(true)) return false;
  File f=LittleFS.open("/SKIN.JSON","w"); if(!f) return false;
  f.print(String("{\"name\":\"") + jsonEsc(name) + "\",\"tokens\":" + tok + "}"); f.close();
  return true;
}
static void loadSkin(){
  if(!LittleFS.begin(true)) return;
  File f=LittleFS.open("/SKIN.JSON","r"); if(!f) return;
  const String j=f.readString(); f.close();
  g_skin = skin::from_json(j.c_str());
  char nm[32]; if (skin::find_value(j.c_str(), "name", nm, sizeof nm) && nm[0]) g_skin_name = nm;
}
static String skinJson(){
  char tok[320]; skin::to_json(g_skin, tok, sizeof tok);
  return String("{\"name\":\"") + jsonEsc(g_skin_name) + "\",\"tokens\":" + tok + "}";
}
static void apiSkin(){ server.send(200, "application/json", skinJson()); }
static void apiSkinSave(){
  if (!webOwnerOk()) { webRefuse(); return; }
  const String body = server.arg("plain");
  if (body.length() == 0 || body.length() > 1024) { server.send(400, "application/json", "{\"error\":\"a skin of up to 1 KB\",\"code\":\"bad_skin\"}"); return; }
  char nm[32] = "";
  String name = skin::find_value(body.c_str(), "name", nm, sizeof nm) ? String(nm) : String("Custom");
  name.trim();
  if (name.length() == 0 || name.length() > 24 || !asciiPrintable(name) || name.indexOf('\\') >= 0 || name.indexOf('"') >= 0) name = "Custom";   // no \ or ": /SKIN.JSON keeps the name as it is
  const skin::Tokens t = skin::from_json(body.c_str());
  if (!saveSkin(name, t)) { server.send(503, "application/json", "{\"error\":\"busy\"}"); return; }
  g_skin = t; g_skin_name = name;
  server.send(200, "application/json", skinJson());
}
static void apiSkinReset(){
  if (!webOwnerOk()) { webRefuse(); return; }
  if (!saveSkin("NEO", skin::neo())) { server.send(503, "application/json", "{\"error\":\"busy\"}"); return; }
  g_skin = skin::neo(); g_skin_name = "NEO";
  server.send(200, "application/json", skinJson());
}
static void sendFont(){
  server.sendHeader("Cache-Control", "public, max-age=31536000, immutable");
  server.send_P(200, "font/woff2", (PGM_P)inter_latin_woff2, inter_latin_woff2_len);
}
//  Web OTA (added by OMEGAWARE): flash a new firmware over WiFi into the
// inactive OTA slot. Uses the WebServer upload stream (Webby is not our
// client-parser firmware). First byte must be 0xE9 (an ESP32 image).
static bool g_ota_ok=false, g_ota_run=false, g_ota_first=false;
// OTA guard: an image is only flashed when it is OUR kind of dongle. (1) From the first 112 bytes (collected across
// chunks): byte0 0xE9, chip id (@12) = ours, flash size (byte3 high nibble) = ours. (2) Every Webby image carries the
// marker "GTIKIND:<board>;" (g_kind_mark, below); the upload is scanned for it and must name OUR board, so a Zero image
// on a SuperMini is refused like a screen image (project_name in the app descriptor is "arduino-lib-builder" for all).
// The inactive slot only becomes bootable at Update.end(), so a refusal at the marker or at the end leaves the dongle as it was.
static const char g_kind_mark[] = "GTIKIND:" WEBBY_BOARD ";";   // referenced by otaScan, so the linker keeps it in the image
static uint8_t g_ota_hdr[112]; static size_t g_ota_hdr_n=0;
static uint8_t g_ota_win[64+1500]; static size_t g_ota_carry=0; static bool g_ota_kind_seen=false;
static const char* g_ota_err=nullptr; static String g_ota_err_txt;
static const char* otaCheckHeader(){
  const uint8_t* h=g_ota_hdr;
  if (h[0]!=0xE9) return "not a firmware image (an ESP32 image starts with 0xE9)";
  uint16_t chip = h[12] | (h[13]<<8);
  if (chip != (uint16_t)ESP_CHIP_ID_ESP32S3) return "wrong chip: this image is not for an ESP32-S3";
  uint32_t fl=ESP.getFlashChipSize(), nib=0; while ((1u<<20)<<nib < fl) nib++;
  if ((h[3]>>4) != nib) { g_ota_err_txt = "wrong flash size: this image is built for a " + String(1u<<(h[3]>>4)) + " MB board, this dongle has " + String(fl/(1u<<20)) + " MB"; return g_ota_err_txt.c_str(); }
  return nullptr;
}
// Look for "GTIKIND:<name>;" in the stream (a 63-byte tail is carried over so a marker split over two chunks is found).
static const char* otaScan(const uint8_t* d, size_t n){
  const size_t pre = 8, ml = strlen(g_kind_mark);
  while (n) {
    size_t take = min(n, sizeof(g_ota_win) - g_ota_carry);
    memcpy(g_ota_win + g_ota_carry, d, take); d += take; n -= take;
    size_t tot = g_ota_carry + take;
    for (size_t i=0; i + pre <= tot; i++) {
      if (g_ota_win[i]!='G' || memcmp(g_ota_win+i, "GTIKIND:", pre)) continue;
      size_t e=i+pre; while (e<tot && e-i<40 && ((g_ota_win[e]>='a'&&g_ota_win[e]<='z')||(g_ota_win[e]>='0'&&g_ota_win[e]<='9'))) e++;
      if (e>=tot && e-i<40) break;   // name not complete yet: the carried tail brings it back with the next chunk
      if (g_ota_win[e]!=';' || e==i+pre) continue;   // the bare "GTIKIND:" literal of this very check is no marker
      if (e-i+1==ml && !memcmp(g_ota_win+i, g_kind_mark, ml)) { g_ota_kind_seen=true; continue; }
      g_ota_err_txt = "wrong board: this image is for '" + String((const char*)g_ota_win+i+pre).substring(0, e-i-pre) + "', this dongle is '" + String(WEBBY_BOARD) + "'";
      return g_ota_err_txt.c_str();
    }
    g_ota_carry = tot < 63 ? tot : 63; memmove(g_ota_win, g_ota_win + tot - g_ota_carry, g_ota_carry);
  }
  return nullptr;
}
static void onOtaUpload(){
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    g_ota_ok=false; g_ota_first=true; g_ota_hdr_n=0; g_ota_err=nullptr; g_ota_carry=0; g_ota_kind_seen=false;
    g_ota_refused = !webOwnerOk(); if (g_ota_refused) { g_ota_run = false; return; }   // 1.6.13: no Update.begin for a stranger
    if (Update.isRunning()) Update.abort();   // 1.6.12: a previous aborted upload must not block this one
    g_ota_run = false;   // started once the first 112 bytes have passed otaCheckHeader()
  } else if (up.status == UPLOAD_FILE_WRITE && !g_ota_refused && !g_ota_err) {
    const uint8_t* d = up.buf; size_t n = up.currentSize;
    if (g_ota_first) {   // collect the header, then decide; Update.begin only for an image of our chip and flash size
      size_t take = min(n, sizeof(g_ota_hdr)-g_ota_hdr_n);
      memcpy(g_ota_hdr+g_ota_hdr_n, d, take); g_ota_hdr_n += take; d += take; n -= take;
      if (g_ota_hdr_n < sizeof(g_ota_hdr)) return;   // header not complete yet (the next chunk carries on)
      g_ota_err = otaCheckHeader(); if (g_ota_err) return;
      g_ota_first=false;
      g_ota_run = Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH);
      if (!g_ota_run) return;
      g_ota_err = otaScan(g_ota_hdr, g_ota_hdr_n);
      if (g_ota_err || Update.write(g_ota_hdr, g_ota_hdr_n) != g_ota_hdr_n) { Update.abort(); g_ota_run=false; return; }
    }
    if (n) {
      g_ota_err = otaScan(d, n);
      if (g_ota_err || Update.write((uint8_t*)d, n) != n) { Update.abort(); g_ota_run=false; }   // 1.6.12: release the slot
    }
  } else if (up.status == UPLOAD_FILE_END && g_ota_run) {
    if (!g_ota_kind_seen) { g_ota_err = "this image has no board marker (older than the OTA guard, or not a Webby image)"; Update.abort(); g_ota_run=false; return; }
    g_ota_ok = Update.end(true);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (g_ota_run) Update.abort(); g_ota_run=false; g_ota_ok=false;   // 1.6.12: a dropped upload left Update "running" until a power cycle
  }
}
static void onOtaDone(){
  if (g_ota_refused) { g_ota_refused = false; webRefuse(); return; }   // 1.6.13
  if (g_ota_ok) { server.send(200, "application/json", "{\"ok\":true,\"status\":\"ok\"}"); delay(600); ESP.restart(); return; }
  if (g_ota_first && !g_ota_err) g_ota_err = "not a firmware image (too short)";   // upload ended before the 112-byte header was complete
  if (g_ota_err) { server.send(400, "application/json", String("{\"ok\":false,\"error\":\"wrong_image\",\"err\":\"") + jsonEsc(String(g_ota_err)) + "\"}"); return; }
  server.send(500, "application/json", String("{\"ok\":false,\"error\":\"update_failed\",\"err\":\"") + jsonEsc(String(Update.errorString())) + "\"}");   // too big for the slot, flash write failed, bad checksum
}

static void apiSystemInfo(){
  String ip = (g_webmode==1) ? WiFi.localIP().toString() : String(AP_IP);
  String j = "{";
  j += "\"firmware\":\""; j += FW_VERSION; j += "\",";
  j += "\"board\":\""; j += WEBBY_BOARD; j += "\",\"board_id\":"; j += String(WEBBY_KIND); j += ",";   // OTA guard
  j += modeFields();
  j += "\"heap_free\":"; j += String((unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL)); j += ",";
  j += "\"psram_free\":"; j += String((unsigned)ESP.getFreePsram()); j += ",";
  j += "\"sd_used_mb\":0,\"sd_total_mb\":0,";
  j += "\"game_count\":0,\"file_count\":0,";
  j += "\"loaded_game\":\""; j += (g_disk_loaded ? jsonEsc(g_loaded_name) : String("none")); j += "\",";
  j += "\"mode\":\""; j += (g_webmode==1 ? "WIFI" : "ESPNOW"); j += "\",";
  j += "\"theme\":\""; j += g_active_theme; j += "\",";
  j += "\"wifi_ip\":\""; j += ip; j += "\",";
  j += "\"wifi_clients\":"; j += String((unsigned)WiFi.softAPgetStationNum()); j += ",";
  j += "\"locked\":"; j += (_owner_count > 0 ? "true" : "false"); j += ",";   // 1.6.13
  j += "\"owners\":"; j += String((unsigned)_owner_count); j += ",";
  j += "\"ap_custom_pass\":"; j += (g_ap_pass.length() ? "true" : "false"); j += ",";
  j += keepFields(); j += ",";   // 1.6.16
  j += "\"internet\":"; j += (g_webmode==1 ? "true" : "false"); j += ",";
  j += "\"internet_ssid\":\""; j += (g_webmode==1 ? jsonEsc(g_ssid) : String("")); j += "\",";
  j += "\"internet_ip\":\""; j += (g_webmode==1 ? ip : String("")); j += "\",";
  j += "\"device\":\"Webby\",\"lang\":\"en\",\"drive_names\":[\"Gotek\"],";   // UI unity: what this dongle can do; the app shows only those tabs and rows
  j += "\"features\":[\"drives\",\"images:any\",\"skins\",\"ota\",\"wifi\",\"fleet\",\"classic\"],";
  j += "\"has_sd\":false,\"has_display\":false,\"has_ota\":true,";
  j += "\"ftp_enabled\":false,\"dav_enabled\":false,\"log_enabled\":false";
  j += "}";
  server.send(200,"application/json", j);
}
static void apiDiskStatus(){
  String j = "{";
  j += "\"loaded\":"; j += (g_disk_loaded?"true":"false"); j += ",";
  j += "\"file\":\""; j += jsonEsc(g_loaded_name); j += "\",";
  j += "\"name\":\""; j += jsonEsc(g_loaded_name); j += "\",";
  j += "\"game\":\""; j += jsonEsc(g_loaded_name); j += "\",";
  j += "\"path\":\"\",\"source\":\""; j += (g_disk_loaded?"USB":""); j += "\",";
  j += "\"disk_num\":"; j += String(g_disk_loaded?1:0); j += ",";
  j += "\"disk_total\":"; j += String(g_disk_loaded?1:0);
  j += "}";
  server.send(200,"application/json", j);
}
static void apiDiskUnload(){
  if (!webOwnerOk()) { webRefuse(); return; }   // 1.6.13
  if (g_disk_loaded) { hardDetach(); g_disk_loaded = false; }
  dirtyReset(); g_loaded_name=""; ledBlue(false); loaderClear(); keepForget();
  server.send(200,"application/json","{\"status\":\"ok\"}");
}
static void apiGamesUploadDone(){
  if (g_up_refused) { g_up_refused = false; g_up_recv = 0; webRefuse(); return; }   // 1.6.13
  if (g_up_overflow) { markDiskEmpty("browser upload too big"); server.send(413,"application/json","{\"error\":\"image too big for the HD ramdisk\"}"); return; }
  if (g_up_recv == 0) { server.send(400,"application/json","{\"error\":\"empty upload\"}"); return; }
  g_loaded_name = g_up_name;
  webFinishLoad();
  String j = "{\"name\":\""; j += jsonEsc(g_up_name); j += "\",\"bytes\":"; j += String((unsigned)g_up_recv); j += "}";
  server.send(200,"application/json", j);
}
static void apiWifiStatus(){
  // 1.6.12: the key set the shared page reads (was sta/ip: the page always said "AP: Off" + "Connecting...")
  bool sta = (WiFi.status()==WL_CONNECTED);
  bool ap  = (WiFi.getMode() & WIFI_MODE_AP) != 0;
  String j = "{\"ap_active\":"; j += (ap?"true":"false");
  j += ",\"ap_ip\":\""; j += (ap ? WiFi.softAPIP().toString() : String("")); j += "\"";
  j += ",\"ap_clients\":"; j += String(ap ? (unsigned)WiFi.softAPgetStationNum() : 0u);
  j += ",\"sta_connected\":"; j += (sta?"true":"false");
  j += ",\"sta_ip\":\""; j += (sta ? WiFi.localIP().toString() : String("")); j += "\"";
  j += ",\"sta_ssid\":\""; j += jsonEsc(g_ssid); j += "\"";
  j += ",\"rssi\":"; j += String(sta ? WiFi.RSSI() : 0);
  j += "}";
  server.send(200,"application/json", j);
}
static void apiConfig(){
  String j = "{";
  j += "\"DISPLAY\":\"SUPERMINI\",\"LASTMODE\":\"ADF\",";
  j += "\"MDNS_NAME\":\"" MDNS_NAME "\",";
  j += "\"WIFI_ENABLED\":\"1\",";
  j += "\"WIFI_CLIENT_ENABLED\":\""; j += (g_webmode==1?"1":"0"); j += "\",";
  j += "\"WIFI_CLIENT_SSID\":\""; j += jsonEsc(g_ssid); j += "\",";
  j += "\"WIFI_CLIENT_PASS\":\"\",";
  j += "\"FTP_ENABLED\":\"0\",\"DAV_ENABLED\":\"0\"";
  j += "}";
  server.send(200,"application/json", j);
}
static void apiConfigSave(){
  if (!webOwnerOk()) { webRefuse(); return; }   // 1.6.13
  String ssid = server.arg("WIFI_CLIENT_SSID");
  String pass = server.arg("WIFI_CLIENT_PASS");
  // 1.6.12: the page posts the whole form with the password MASKED (empty). Empty = keep the
  // stored one, and only a real change saves + reboots. Save on the Config tab used to write
  // PASS= blank and strand the dongle on its own AP.
  if (pass.length() == 0) pass = g_pass;
  const bool changed = ssid.length() && (ssid != g_ssid || pass != g_pass);
  if (changed) { saveWifiCfg(ssid, pass); server.send(200,"application/json","{\"status\":\"ok\",\"reboot\":true}"); delay(400); ESP.restart(); return; }
  server.send(200,"application/json","{\"status\":\"ok\"}");
}
static void apiReboot(){ if (!webOwnerOk()) { webRefuse(); return; } server.send(200,"application/json","{\"status\":\"ok\"}"); delay(300); ESP.restart(); }
static const char* const THEME_NAMES[] = { "NEO","AMIGA_WB2","AMIGA_WB13","PAPER_WHITE","MIDNIGHT","PHOSPHOR","OMEGA_DARK" };   // 1.6.4: one list for /list and /activate | 1.6.11: + NEO (the GTi look; needs the shared webui.h with the NEO preset)
static bool themeKnown(const String& n){ for (auto t : THEME_NAMES) if (n == t) return true; return false; }
static void apiThemesList(){
  String j = "{\"active\":\""; j += g_active_theme;
  j += "\",\"themes\":[";
  for (size_t i = 0; i < sizeof(THEME_NAMES)/sizeof(THEME_NAMES[0]); i++) { if (i) j += ","; j += "\""; j += THEME_NAMES[i]; j += "\""; }
  j += "]}";
  server.send(200,"application/json", j);
}

static void sendDonglePage(){   // size-trim: stored gzipped (dongle_page.h)
  server.sendHeader("Content-Encoding","gzip");
  server.send_P(200, "text/html", (PGM_P)dongle_page_gz, dongle_page_gz_len);
}
static void handleWebUI(){
  // UI unity: the one app in every mode (it has Wi-Fi setup and loading a disk); the setup page with the access point
  // and ESP-NOW stays at /classic, linked from More.
  server.sendHeader("Content-Encoding","gzip");
  server.sendHeader("Cache-Control","no-cache");
  server.send_P(200, "text/html", (PGM_P)app_page_gz, app_page_gz_len);
}

static void handleRoot(){ sendDonglePage(); }

//  FLEET: per-device identity from the STA MAC 
static String discoId(){ uint8_t m[6] = {0}; esp_read_mac(m, ESP_MAC_WIFI_STA);   // 1.6.8: same value as WiFi.macAddress(), but valid before the radio starts
  char b[13]; snprintf(b,sizeof(b),"%02X%02X%02X%02X%02X%02X",m[0],m[1],m[2],m[3],m[4],m[5]); return String(b); }
// #name: sanitizeName + discoName are defined up top (before statusJson) so
// there is no forward-reference  that avoided arduino's prototype generator
// running and mis-emitting prototypes for the raw-string portal JS.
//  FLEET: "I'm alive" discovery beacon  home-WiFi (STA) only, every 12 s 
// JSON per the Fleet Discovery design; consumed by the app (direct listen) and
// the browser-master (/api/fleet). NOT sent in AP/ESP-NOW mode (no LAN to serve).
static void sendAliveBeacon(){
  if (g_webmode != 1 || WiFi.status() != WL_CONNECTED) return;
  IPAddress ip = WiFi.localIP();
  String j = "{\"gti\":1";
  j += ",\"id\":\"";    j += discoId();      j += "\"";
  j += ",\"name\":\"";  j += discoName();    j += "\"";
  j += ",\"ip\":\"";    j += ip.toString();  j += "\"";
  j += ",\"board\":\"" WEBBY_BOARD "\"";   // 1.6.8: "supermini" or "zero"
  j += ",\"fw\":\"";    j += FW_VERSION;     j += "\"";
  j += ",\"hd\":true";
  j += ",\"port\":80";
  j += ",\"tcp\":";     j += String(TCP_PORT);
  j += ",\"loaded\":";  j += (g_disk_loaded?"true":"false");
  j += ",\"disk\":\"";  j += jsonEsc(g_loaded_name); j += "\"";
  j += "}";
  IPAddress sub = ip; sub[3] = 255;   // subnet-directed + global broadcast (APs vary)
  _disco.beginPacket(sub, GTI_DISCO_PORT);                         _disco.write((const uint8_t*)j.c_str(), j.length()); _disco.endPacket();
  _disco.beginPacket(IPAddress(255,255,255,255), GTI_DISCO_PORT);  _disco.write((const uint8_t*)j.c_str(), j.length()); _disco.endPacket();
}

//  FLEET: peer roster (from beacons) + lowest-MAC master election 
struct FleetPeer { String id, name, ip, fw; bool hd; bool loaded; bool isPanel; uint32_t seen; };   // #rule: isPanel = a screen; a screen always leads, so dongles defer
static FleetPeer g_peers[16]; static int g_peer_n = 0;
static bool      g_is_master = false;
static uint32_t  g_next_elect_ms = 0;
#define FLEET_STALE_MS 62000   // 1.6.12: drop a peer unheard for >62 s (5 missed beacons; was 3 - a few lost broadcasts on a weak link made two leaders)

static String jf(const String& s, const char* key){   // tiny "key":"val" / "key":val extractor
  String k = String("\"") + key + "\":";
  int i = s.indexOf(k); if (i < 0) return "";
  i += k.length(); if (i >= (int)s.length()) return "";
  if (s[i]=='"'){ int e=s.indexOf('"', i+1); return e<0 ? String("") : s.substring(i+1, e); }
  int e=i; while(e<(int)s.length() && s[e]!=',' && s[e]!='}') e++;
  return s.substring(i, e);
}
static void fleetUpsert(const String& id,const String& name,const String& ip,const String& fw,bool hd,bool loaded,bool isPanel){
  for(int i=0;i<g_peer_n;i++) if(g_peers[i].id==id){ g_peers[i].name=name; g_peers[i].ip=ip; g_peers[i].fw=fw; g_peers[i].hd=hd; g_peers[i].loaded=loaded; g_peers[i].isPanel=isPanel; g_peers[i].seen=millis(); return; }
  if(g_peer_n<16){ g_peers[g_peer_n].id=id; g_peers[g_peer_n].name=name; g_peers[g_peer_n].ip=ip; g_peers[g_peer_n].fw=fw; g_peers[g_peer_n].hd=hd; g_peers[g_peer_n].loaded=loaded; g_peers[g_peer_n].isPanel=isPanel; g_peers[g_peer_n].seen=millis(); g_peer_n++; }
}
static void fleetPrune(){
  uint32_t now=millis(); int w=0;
  for(int i=0;i<g_peer_n;i++) if(now-g_peers[i].seen < FLEET_STALE_MS){ if(w!=i) g_peers[w]=g_peers[i]; w++; }
  g_peer_n=w;
}
static void pollDisco(){   // read sibling beacons off the discovery socket
  for(int guard=0; guard<8; guard++){
    int sz=_disco.parsePacket(); if(sz<=0) return;
    char buf[600]; int n=_disco.read((uint8_t*)buf, sizeof(buf)-1); if(n<=0) return; buf[n]=0;
    String s(buf); if(s.indexOf("\"gti\":1")<0) continue;
    String id=jf(s,"id"); if(id.length()==0 || id==discoId()) continue;   // ignore self
    fleetUpsert(id, jf(s,"name"), jf(s,"ip"), jf(s,"fw"), jf(s,"hd")=="true", jf(s,"loaded")=="true", jf(s,"role")=="panel");
  }
}
// 1.6.11: the leader answers to gotekomega.local AND keeps its own gotekomega-<mac>.local (a delegated mDNS
// host on the same IP), so a bookmark or a paired screen's lookup of the own name keeps working.
static void mdnsKeepOwnName(){
  if (WiFi.status() != WL_CONNECTED) return;
  mdns_ip_addr_t a = {}; a.addr.type = ESP_IPADDR_TYPE_V4; a.addr.u_addr.ip4.addr = (uint32_t)WiFi.localIP(); a.next = nullptr;
  if (mdns_delegate_hostname_add(discoName().c_str(), &a) == ESP_OK) Serial.printf("[FLEET] also %s.local\n", discoName().c_str());
}
static void doElection(){   // a screen always leads; otherwise the lowest MAC wears the gotekomega hat
  fleetPrune();
  String me=discoId(); bool master=true;
  for(int i=0;i<g_peer_n;i++) if(g_peers[i].isPanel){ master=false; break; }   // #rule: a panel (screen) is present -> it is the leader, dongles defer (stay gotekomega-<mac>.local)
  if(master) for(int i=0;i<g_peer_n;i++) if(g_peers[i].id < me){ master=false; break; }
  if(master!=g_is_master){
    g_is_master=master;
    MDNS.end();
    if(master) MDNS.begin(MDNS_NAME); else MDNS.begin(discoName().c_str());
    MDNS.addService("http","tcp",80);
    if(master) mdnsKeepOwnName();   // 1.6.11: both names on the leader
    Serial.printf("[FLEET] now %s -> %s.local\n", master?"MASTER":"slave", master?MDNS_NAME:discoName().c_str());
  }
}
static void apiFleet(){
  fleetPrune();
  String ip = (g_webmode==1) ? WiFi.localIP().toString() : String(AP_IP);
  String j = "{\"master\":\""; j += (g_is_master ? discoId() : String("")); j += "\",\"self\":\""; j += discoId(); j += "\",\"devices\":[";
  j += "{\"id\":\""; j+=discoId(); j+="\",\"name\":\""; j+=discoName(); j+="\",\"ip\":\""; j+=ip;
  j += "\",\"fw\":\""; j+=FW_VERSION; j+="\",\"hd\":true,\"self\":true,\"master\":"; j+=(g_is_master?"true":"false"); j+="}";
  for(int i=0;i<g_peer_n;i++){
    j += ",{\"id\":\""; j+=g_peers[i].id; j+="\",\"name\":\""; j+=jsonEsc(g_peers[i].name);
    j += "\",\"ip\":\""; j+=g_peers[i].ip; j+="\",\"fw\":\""; j+=jsonEsc(g_peers[i].fw);
    j += "\",\"hd\":"; j+=(g_peers[i].hd?"true":"false"); j+=",\"self\":false,\"master\":false}";
  }
  j += "]}";
  server.send(200,"application/json", j);
}

// 1.6.11: the phone's own "sign in to network" window (captive portal) is a limited browser - no file
// upload, and it closes as soon as you choose to keep the network. A request for any host other than
// this dongle (the phone's internet check: generate_204, hotspot-detect, allawnos, msftconnecttest ...)
// gets a signpost page instead of the app: keep the network, then open 192.168.4.1 in the real browser.
static const char CAPTIVE_HTML[] PROGMEM = R"CAPHTML(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Gotek OMEGA</title><style>
body{margin:0;background:#0b0e22;color:#e9ecf5;font-family:system-ui,sans-serif;display:flex;justify-content:center}
.c{max-width:420px;margin:32px 16px;padding:22px;background:#181c31;border:1px solid #3b4570;border-radius:16px}
h1{font-size:20px;margin:0 0 4px}.ap{color:#3fe0e8;font-weight:700}p{color:#9aa3c0;line-height:1.45}
ol{padding-left:20px;line-height:1.6}li{margin:8px 0}
.u{display:block;margin:14px 0 6px;padding:14px;border-radius:12px;background:#0b0e22;border:1px solid #3fe0e8;
color:#3fe0e8;font-size:24px;font-weight:700;text-align:center;text-decoration:none;letter-spacing:.5px}
.n{font-size:12px;color:#7d86a6;text-align:center}
</style></head><body><div class="c">
<h1 id="h">Connected</h1><div class="ap" id="ap">GotekOMEGA</div>
<ol><li id="s1">Tap &#8942; / Menu and choose "Use this network as is" (or "Keep Wi-Fi").</li>
<li id="s2">Open your normal browser and go to:</li></ol>
<a class="u" href="http://192.168.4.1/" target="_blank" rel="noopener">192.168.4.1</a>
<p class="n" id="n">This small sign-in window cannot upload disks. Everything works in the browser.</p>
</div><script>
var T={en:["Connected","Tap ⋮ / Menu and choose \"Use this network as is\" (or \"Keep Wi-Fi\").","Open your normal browser and go to:","This small sign-in window cannot upload disks. Everything works in the browser."],
nl:["Verbonden","Tik op ⋮ / Menu en kies \"Netwerk gebruiken zoals het is\" (of \"Wi-Fi behouden\").","Open je gewone browser en ga naar:","Dit kleine inlogvenster kan geen disks uploaden. In de browser werkt alles."],
de:["Verbunden","Tippe auf ⋮ / Menü und wähle \"Netzwerk unverändert nutzen\" (oder \"WLAN behalten\").","Öffne deinen normalen Browser und gehe zu:","Dieses kleine Anmeldefenster kann keine Disketten hochladen. Im Browser geht alles."],
fr:["Connecté","Touchez ⋮ / Menu et choisissez \"Utiliser ce réseau tel quel\" (ou \"Garder le Wi-Fi\").","Ouvrez votre navigateur habituel et allez à :","Cette petite fenêtre de connexion ne peut pas envoyer de disques. Tout marche dans le navigateur."],
it:["Connesso","Tocca ⋮ / Menu e scegli \"Usa questa rete così com'è\" (o \"Mantieni Wi-Fi\").","Apri il tuo browser e vai a:","Questa piccola finestra di accesso non può caricare dischi. Nel browser funziona tutto."],
es:["Conectado","Toca ⋮ / Menú y elige \"Usar esta red tal cual\" (o \"Mantener Wi-Fi\").","Abre tu navegador normal y ve a:","Esta pequeña ventana de acceso no puede subir discos. En el navegador funciona todo."],
pl:["Połączono","Dotknij ⋮ / Menu i wybierz \"Użyj tej sieci bez zmian\" (lub \"Zachowaj Wi-Fi\").","Otwórz zwykłą przeglądarkę i wejdź na:","To małe okno logowania nie wyśle dysków. W przeglądarce działa wszystko."],
cs:["Připojeno","Klepněte na ⋮ / Menu a zvolte \"Použít síť tak, jak je\" (nebo \"Ponechat Wi-Fi\").","Otevřete běžný prohlížeč a přejděte na:","Toto malé přihlašovací okno neumí nahrát disky. V prohlížeči funguje vše."]};
var L=(localStorage.getItem("lang")||navigator.language||"en").slice(0,2).toLowerCase();var t=T[L]||T.en;
document.getElementById("h").textContent=t[0];document.getElementById("s1").textContent=t[1];
document.getElementById("s2").textContent=t[2];document.getElementById("n").textContent=t[3];
document.getElementById("ap").textContent="%AP%";
</script></body></html>)CAPHTML";
static bool isPortalProbe(){   // AP mode only; our own address and *.local names get the real pages
  if (!g_dns_up) return false;
  String h = server.hostHeader(); int c = h.indexOf(':'); if (c >= 0) h = h.substring(0, c);
  h.toLowerCase();
  return h.length() && h != "192.168.4.1" && !h.endsWith(".local");
}
static void sendCaptive(){
  String pg = FPSTR(CAPTIVE_HTML); pg.replace("%AP%", g_ap_name);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/html", pg);
}

static void startWebServer(){
  // PANEL: Dimmy's SPA is the front door; the old simple page stays at /classic.
  server.on("/", HTTP_GET, [](){ if (isPortalProbe()) { sendCaptive(); return; } handleWebUI(); });   // 1.6.11: signpost in the phone's sign-in window
  server.on("/classic", HTTP_GET, handleRoot);
  server.on("/app", HTTP_GET, [](){ server.sendHeader("Location", "/"); server.send(302, "text/plain", ""); });   // UI unity: the app is at / now
  server.on("/fonts/inter-latin.woff2", HTTP_GET, sendFont);
  server.on("/api/skin",       HTTP_GET,  apiSkin);
  server.on("/api/skin",       HTTP_POST, apiSkinSave);
  server.on("/api/skin/reset", HTTP_POST, apiSkinReset);
  // legacy simple endpoints (kept  the /classic page and any old clients use them)
  server.on("/status", HTTP_GET, [](){ server.send(200,"application/json", statusJson()); });
  server.on("/upload", HTTP_POST, handleUploadDone, handleUpload);
  server.on("/eject", HTTP_POST, handleEjectWeb);
  server.on("/scan",     HTTP_GET,  handleScan);
  server.on("/savewifi", HTTP_POST, handleSaveWifi);
  server.on("/espnow", HTTP_POST, handleEspnowWeb);
  server.on("/api/mode", HTTP_GET,  apiModeGet);    // 1.6.15
  server.on("/api/mode", HTTP_POST, apiModeSet);
  server.on("/api/keep", HTTP_GET,  apiKeepGet);    // 1.6.16
  server.on("/api/keep", HTTP_POST, apiKeepSet);
  server.on("/api/ap", HTTP_POST, apiApSave);   // 1.6.13: own AP name / password
  // PANEL: /api/* shim the SPA calls (has_sd:false dongle surface)
  server.on("/api/system/info",  HTTP_GET,  apiSystemInfo);
  server.on("/api/disk/status",  HTTP_GET,  apiDiskStatus);
  server.on("/api/disk/unload",  HTTP_POST, apiDiskUnload);
  server.on("/api/games/upload", HTTP_POST, apiGamesUploadDone, handleUpload);
  server.on("/api/games/list",   HTTP_GET,  [](){ server.send(200,"application/json","{\"games\":[]}"); });
  server.on("/api/wifi/status",  HTTP_GET,  apiWifiStatus);
  server.on("/api/wifi/scan",    HTTP_GET,  handleScan);   // 1.6.12: the page's Scan button (was only /scan)
  server.on("/api/config",       HTTP_GET,  apiConfig);
  server.on("/api/config",       HTTP_POST, apiConfigSave);
  server.on("/api/system/reboot",HTTP_POST, apiReboot);
  server.on("/api/system/ota",   HTTP_POST, onOtaDone, onOtaUpload);   // OMEGAWARE: web OTA
  // PANEL: theme gallery (built-in presets, no card needed)
  server.on("/api/themes/list", HTTP_GET,  apiThemesList);
  server.on("/api/fleet",       HTTP_GET,  apiFleet);        // FLEET roster
  // API misses -> clean 404 JSON (SPA tolerates it); everything else -> captive portal to /
  server.onNotFound([](){
    String u = server.uri();
    // theme gallery activate: /api/themes/<name>/activate  - 1.6.4 (#24): POST only + whitelist
    // (was: any method, any name -> LittleFS write on a GET)
    if (u.startsWith("/api/themes/") && u.endsWith("/activate")) {
      if (server.method() != HTTP_POST) { server.send(405,"application/json","{\"error\":\"POST only\"}"); return; }
      int a = 12; int b = u.lastIndexOf("/activate");   // 12 = strlen("/api/themes/")
      String nm = (b > a) ? u.substring(a, b) : String("");
      if (!themeKnown(nm)) { server.send(400,"application/json","{\"error\":\"unknown theme\"}"); return; }
      if (!webOwnerOk()) { webRefuse(); return; }   // 1.6.13
      g_active_theme = nm; saveTheme(g_active_theme);   // PANEL: remember across reboots
      server.send(200,"application/json","{\"status\":\"ok\"}"); return;
    }
    if (u.startsWith("/api/")) { server.send(404,"application/json","{\"error\":\"not found\"}"); return; }
    if (isPortalProbe()) { sendCaptive(); return; }   // 1.6.11: the phone's internet check -> signpost page
    server.sendHeader("Location","/"); server.send(302,"text/plain","");   // captive portal
  });
  server.begin();
}

//  base BOOT-button owner-lock gesture (unchanged) 
#define BOOT_PAIR_MS   5000
#define BOOT_WIPE_MS   15000
#define BOOT_REVERT_MS   3000    // WEBBY: in Wi-Fi mode, hold BOOT >=3s to revert to ESP-NOW (keeps creds)
#define BOOT_WIFIWIPE_MS 10000   // WEBBY: hold BOOT >=10s to also wipe saved SSID/PASS
#define ENROLL_WIN_MS  120000   // WEBBY 1.6.13: 2 min (was 30 s) - the window also lets a phone join the AP and reach the page
static bool serviceBootButton(){
  uint32_t now = millis();
  static bool held_prev = false; static uint32_t held_t0 = 0; static uint8_t upCount = 8;
  bool raw = (digitalRead(BOOT_PIN) == LOW);
  if (raw) upCount = 0; else if (upCount < 250) upCount++;
  bool down = (upCount < 8); bool phase = (now / 180) & 1; static bool wipedHold = false;

  // WEBBY: when configured for home Wi-Fi, BOOT-hold is the physical escape back to
  // ESP-NOW (mirrors the web "Disconnect Wi-Fi -> ESP-NOW" button). >=3s flips to
  // ESP-NOW keeping the saved creds; >=10s also wipes SSID/PASS. Owner-lock pairing
  // is an ESP-NOW-mode activity, so it keeps BOOT only while already in ESP-NOW mode.
  if (g_modeStr == "WIFI") {
    static uint32_t wrt0 = 0; static bool wrPrev = false;
    if (down) {
      if (!wrPrev) { wrPrev = true; wrt0 = now; }
      uint32_t wheld = now - wrt0;
      if      (wheld >= BOOT_WIFIWIPE_MS) setLeds(true, false);    // solid red = wipe armed
      else if (wheld >= BOOT_REVERT_MS)   setLeds(phase, false);   // red blink  = flip armed
      else                                setLeds(false, phase);   // blue blink = holding
      return true;
    }
    if (wrPrev) {
      uint32_t wheld = now - wrt0; wrPrev = false; setLeds(false, false);
      if (wheld >= BOOT_WIFIWIPE_MS) {
        wipeWifiCreds();
        oledStatus("Gotek OMEGA " FW_VERSION, "Wi-Fi WIPED", "Creds cleared", "Rebooting...");
        delay(600); ESP.restart();
      } else if (wheld >= BOOT_REVERT_MS) {
        setModeEspnow();
        oledStatus("Gotek OMEGA " FW_VERSION, "Wi-Fi OFF", "Back to ESP-NOW", "Rebooting...");
        delay(600); ESP.restart();
      }
      return true;
    }
    return false;
  }

  if (g_enroll_open && now > g_enroll_until) g_enroll_open = false;
  if (down) {
    if (!held_prev) { held_prev = true; held_t0 = now; wipedHold = false; }
    uint32_t held = now - held_t0;
    if (held >= BOOT_WIPE_MS && !wipedHold) { wipeOwners(); wipedHold = true; }
    if (wipedHold) setLeds(true,false); else if (held >= BOOT_PAIR_MS) setLeds(false,phase); else setLeds(phase,false);
    return true;
  }
  if (held_prev) {
    uint32_t held = now - held_t0; held_prev = false; setLeds(false,false);
    if (!wipedHold && held >= BOOT_PAIR_MS) { g_enroll_open = true; g_enroll_until = now + ENROLL_WIN_MS; }
    return true;
  }
  if (g_enroll_open) { setLeds(false, phase); return true; }
  return false;
}

// ============================================================================
// SETUP
// ============================================================================
static void startEspnowApMode(){
  // base radio: own AP on ch6 + ESP-NOW (so a GTi can drive it), TCP app server,
  // captive-portal DNS, and the web page served on 192.168.4.1.
  WiFi.mode(WIFI_AP_STA);
  // Unique AP name per device: two dongles in one room both broadcasting
  // "GotekOMEGA" is impossible to tell apart (you configure the wrong one).
  // 1.6.8: WiFi.macAddress() asks the station interface, which only exists once the radio's
  // start event has run - straight after WiFi.mode() it doesn't yet, the call fails and apm stayed
  // zero, so EVERY dongle was "GotekOMEGA-0000". esp_read_mac() reads the chip's own number and needs
  // no radio. SoftAP MAC = the BSSID the dongle broadcasts = its identity (Wire Protocol Registry).
  static bool evReg = false;   // 1.6.15: this also runs at runtime (home link lost) - register the AP gate only once
  if (!evReg) { evReg = true;
  WiFi.onEvent(apStationEvent, ARDUINO_EVENT_WIFI_AP_STACONNECTED);   // 1.6.13: the AP gate, registered before the first station can arrive
  WiFi.onEvent(apStationEvent, ARDUINO_EVENT_WIFI_AP_STADISCONNECTED); }
  applyApConfig();   // 1.6.13: GotekOMEGA-XXXX / gotek1234 unless this dongle got its own name / password
  char apline[40]; snprintf(apline, sizeof(apline), "AP: %s", g_ap_name);
  delay(300);
  static bool tcpUp = false; if (!tcpUp) { tcpUp = true; _tcpServer.begin(); }   // 1.6.15: already listening after a runtime fallback
  if (g_pref != "link") { dnsServer.start(53, "*", IPAddress(192,168,4,1)); g_dns_up = true; }   // 1.6.15: link mode has no captive portal

  if (ESP_NOW.begin()) {
    ESP_NOW.onNewPeer(onNewPeer, nullptr);
    _bcastPeer = new XiaoPeer(ESP_NOW.BROADCAST_ADDR, ESPNOW_CHANNEL, WIFI_IF_STA, nullptr);
    if (!_bcastPeer->add_peer()) { delete _bcastPeer; _bcastPeer=nullptr; }
    if (_paired) {
      _wavePeer = new XiaoPeer(_wave_mac, ESPNOW_CHANNEL, WIFI_IF_STA, nullptr);
      if (!_wavePeer->add_peer()) { delete _wavePeer; _wavePeer=nullptr; }
    }
  }
  // Webby is unlocked by default: with no enrolled owner, hold the enrol window
  // open so a GTi can pair without the BOOT-button dance. 1.6.13: not after a failed home join - away
  // from home the first screen that scans must not become the owner (see PAIR_HELLO).
  if (_owner_count == 0 && !g_fallback_espnow) { g_enroll_open = true; g_enroll_until = millis() + 6UL*60UL*1000UL; }
  if (g_fallback_espnow) Serial.printf("[LOCK] ESP-NOW by fallback: pairing needs BOOT 5 s (%u owner(s))\n", (unsigned)_owner_count);

  // Broadcast hello burst so a GTi can discover us (web stays responsive meanwhile).
  oledStatus("Gotek OMEGA " FW_VERSION, apline, WiFi.softAPIP().toString(), "Broadcasting...");
  uint32_t t0 = millis();
  while (millis()-t0 < (uint32_t)(_paired ? 8000 : 3000)) {
    PktHello hello = {}; hello.type = PKT_PAIR_HELLO; WiFi.softAPmacAddress(hello.mac);
    strncpy(hello.ip, AP_IP, 15); hello.pad[0] = SAVE_PROTO_VER;
    hello.pad[1] = 1; hello.pad[2] = WEBBY_KIND; wrLE32(hello.pad + 3, MAX_FILE_BYTES);   // 1.6.12: same capability fields as the pairing reply
    if (_bcastPeer) _bcastPeer->send_pkt((uint8_t*)&hello, sizeof(hello));
    if (_wavePeer)  _wavePeer->send_pkt((uint8_t*)&hello, sizeof(hello));
    RxPkt pkt; while (xQueueReceive(_rxQueue, &pkt, 0) == pdTRUE) handleESPNOW(pkt.data, pkt.len, pkt.src);
    WiFiClient c = _tcpServer.accept(); if (c) handleTCPClient(c);
    server.handleClient(); dnsServer.processNextRequest();
    delay(120);
    if (_paired && _wavePeer) break;
  }
  setLeds(false, g_disk_loaded);
}

// 1.6.15: the home link dropped for FALLBACK_LOST_MS while joined: own AP + ESP-NOW now, WITHOUT a restart, so a loaded
// RAM disk and pending saves survive. Coming back is the 3-minute idle retry in loop() (a restart, only while nobody uses the dongle).
static void fallbackToAp(){
  Serial.println("[WIFI] home link lost - falling back to the own AP + ESP-NOW");
  MDNS.end(); _disco.stop();
  WiFi.disconnect(true, false);
  g_webmode = 0; g_join_failed = true; g_fallback_espnow = true; g_join_retry_ms = millis(); g_fallback_since = millis(); g_is_master = false;
  startEspnowApMode();
}

void setup() {
  Serial.begin(115200); delay(200);
  ledInit(); pinMode(BOOT_PIN, INPUT_PULLUP);
  _rxQueue = xQueueCreate(32, sizeof(RxPkt));

  loadWifiCfg();      // 1.6.16: first - KEEP= (and LED=) are needed before the RAM disk is built

  // PSRAM ramdisk
  g_disk = (uint8_t*)ps_malloc((size_t)TOTAL_SECTORS*SECTOR_SIZE);
  if (!g_disk) g_disk = (uint8_t*)malloc((size_t)TOTAL_SECTORS*SECTOR_SIZE);
  if (!g_disk) { Serial.println("[FATAL] RAM disk alloc failed \u2014 enable PSRAM (QSPI) in the board menu, or the disk is too big for this board's PSRAM"); oledStatus("FATAL: no RAM","Set PSRAM=QSPI","in board menu",""); while(true){ledRed(true);delay(200);ledRed(false);delay(200);} }
  build_volume("DISK.ADF", ADF_DEFAULT_SIZE);
  bool kept = keepRestore();   // 1.6.16: the last DD disk comes back before USB is up

  // USB MSC
  USB.onEvent(usbEventCb);
  MSC.vendorID("ESP32"); MSC.productID("GOTEK"); MSC.productRevision("1.0");
  MSC.onRead(onRead); MSC.onWrite(onWrite); MSC.mediaPresent(true);
  MSC.begin(TOTAL_SECTORS, SECTOR_SIZE); USB.begin();
  if (kept) { g_disk_loaded = true; g_usb_online = true; ledBlue(true); }   // 1.6.16: media is present from the first enumeration, the Gotek sees the disk at once
  else hardDetach();

  loadConfig();       // enrolled owners (used in ESPNOW mode)
  fixPref();          // 1.6.15: PREF= (or derived from MODE=/SSID= for a file written by older firmware)
  loadTheme();        // PANEL: last-chosen web theme
  loadSkin();         // UI unity: the app's skin (NEO when none)

  // WEBBY: pick the radio mode.
  bool tryWifi = (g_pref == "auto" && g_ssid.length() > 0);
  g_webmode = 0;
  if (tryWifi) {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);   // OMEGAWARE: kill modem power-save  as the disk RECEIVER, a sleeping STA delays TCP ACKs and drops LAN flings mid-transfer; off = reliable flings
    WiFi.setHostname(discoName().c_str());   // FLEET: router table shows gotek-xxxx, not "espressif"
    // Two attempts: ESP32 STA frequently misses the first join and takes the retry.
    for (int attempt = 0; attempt < 2 && WiFi.status() != WL_CONNECTED; attempt++) {
      if (attempt) { WiFi.disconnect(true); delay(400); }
      WiFi.begin(g_ssid.c_str(), g_pass.c_str());
      uint32_t t0 = millis();
      while (WiFi.status() != WL_CONNECTED && millis()-t0 < 12000) { ledRed(((millis()/200)&1)); delay(50); }
    }
    ledRed(false);
    g_join_failed = (WiFi.status() != WL_CONNECTED);
    g_fallback_espnow = g_join_failed;   // 1.6.13: creds saved but no router = away from home
    g_fallback_since = g_join_failed ? millis() : 0;   // 1.6.15
    g_join_retry_ms = millis();
    if (WiFi.status() == WL_CONNECTED) {
      g_webmode = 1;
      g_is_master = false;
      if (MDNS.begin(discoName().c_str())) MDNS.addService("http","tcp",80);   // start as self; election may promote to gotekomega.local
      _tcpServer.begin();        // app can reach us over the LAN too
      _disco.begin(GTI_DISCO_PORT);   // FLEET: open discovery socket
      g_next_alive_ms = 0;            // FLEET: beacon on the next loop tick
      g_next_elect_ms = millis() + ALIVE_BEACON_MS + 3000;   // 1.6.12: first election only after a full beacon round - at +2 s the roster was always empty and every boot took gotekomega.local for 12 s
      setLeds(false, true);      // blue = connected/ready
      Serial.printf("[WIFI] joined %s  IP %s  host %s  (gotekomega.local)\n", g_ssid.c_str(), WiFi.localIP().toString().c_str(), discoName().c_str());
    }
  }
  if (g_webmode == 0) {
    startEspnowApMode();         // no creds / MODE=ESPNOW / STA join failed -> AP + ESP-NOW
  }

  startWebServer();
}

// ============================================================================
// LOOP
// ============================================================================
void loop() {
  ledTick();
  if (g_ap_reapply_ms && millis() > g_ap_reapply_ms) { g_ap_reapply_ms = 0; applyApConfig(); }   // 1.6.13: new AP name/password, after the reply left
  apSweepStrangers();   // 1.6.13: non-owners already on the AP when the lock turned on
  if (g_webmode == 0 && !g_ap_reapply_ms && (g_pref == "link" && !g_enroll_open) != g_ap_hidden) g_ap_reapply_ms = millis() + 300;   // 1.6.15: link mode shows the AP only while pairing is open
  if (g_webmode == 1 && g_pref == "auto") {   // 1.6.15: live fallback
    static uint32_t lostT = 0; static bool lost = false;
    if (WiFi.status() == WL_CONNECTED) lost = false;
    else if (!lost) { lost = true; lostT = millis(); }
    else if (millis() - lostT > FALLBACK_LOST_MS) { lost = false; fallbackToAp(); }
  }
  if (g_mode_pending && !g_disk_loaded && g_dirty_count == 0) { Serial.println("[MODE] idle - applying the new mode"); delay(50); ESP.restart(); }   // 1.6.15
  server.handleClient();
  if (g_dns_up) dnsServer.processNextRequest();

  // ESP-NOW control queue (only meaningful in AP/ESP-NOW mode; harmless otherwise)
  RxPkt pkt; while (xQueueReceive(_rxQueue, &pkt, 0) == pdTRUE) handleESPNOW(pkt.data, pkt.len, pkt.src);

  // TCP app transfers (begun in both modes)
  WiFiClient client = _tcpServer.accept();
  if (client) handleTCPClient(client);
  keepLoop();   // 1.6.16: save / re-save the kept disk, one chunk per pass

  // 1.6.12: a home join that failed at boot (router still coming up after a power cut) is
  // retried with a clean restart every 3 min - only while nobody is using the dongle. Before:
  // two 12 s tries, then the own AP for good, which looked like a lost configuration.
  if (g_join_failed && g_webmode == 0 && !g_disk_loaded && g_dirty_count == 0 && WiFi.softAPgetStationNum() == 0 && (millis() - g_join_retry_ms) > WIFI_RETRY_MS) {
    Serial.println("[WIFI] home join failed at boot - restarting to try again"); delay(50); ESP.restart();
  }

  bool dirtyWaiting = (g_dirty_count > 0 && g_last_write_ms && (millis()-g_last_write_ms) > SAVE_SETTLE_MS);
  if (dirtyWaiting && millis() > g_next_beacon_ms) { sendDirtyBeacon(); g_next_beacon_ms = millis()+SAVE_BEACON_MS; }
  if (millis() > g_next_status_ms) { sendStatusBeacon(); g_next_status_ms = millis()+STATUS_BEACON_MS; }
  if (g_webmode==1 && millis() > g_next_alive_ms) { sendAliveBeacon(); g_next_alive_ms = millis()+ALIVE_BEACON_MS; }   // FLEET beacon
  if (g_webmode==1) pollDisco();                                                                                       // FLEET listen
  if (g_webmode==1 && millis() > g_next_elect_ms) { doElection(); g_next_elect_ms = millis()+4000; }                    // FLEET elect

  if (!serviceBootButton()) {
    if (dirtyWaiting)          setLeds(true, true);
    else if (g_webmode==0 && !_paired) setLeds(false, (millis()/1000)&1);
  }
  delay(2);
}

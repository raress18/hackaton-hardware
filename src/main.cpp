// FestMesh gateway - firmware ESP32. Arhitectura si motivele ei: vezi
// CLAUDE.md.
//
//   telefon --BLE--> gateway --ESP-NOW--> ... --ESP-NOW--> casa grupului
//   telefon <--BLE-- gateway <--ESP-NOW-- ... <--ESP-NOW--      (raspuns)
//
// Plan de control (doar intre gateway-uri):
//   HELLO  broadcast la ~2.5 s, doar catre vecinii directi, fara retransmitere.
//          Contine vecinii auziti + cat de bine ii auzim. De aici: ETX =
//          1/(df*dr). Vecin fara HELLO 10 s -> legatura moarta.
//   LSA    flooding cu numar de secventa (dedup): vecinii + costul (ETX).
//          La schimbare + reimprospatare la 3 min. Dijkstra -> tabela de
//          rutare.
// Plan de date:
//   DATA   unicast hop cu hop (src, dst, TTL), NICIODATA flooding.
//
// Casa grupului: consistent hashing, FNV-1a, 16 noduri virtuale per gateway,
// inel din gateway-urile accesibile (din link-state). Casa tine ultima locatie
// a fiecarui membru (soft state, expira) si raspunde cu locatiile celorlalti.
// Nu exista registru "telefon -> gateway".
//
// Telefon <-> gateway: Nordic UART Service, fara pairing, conexiuni scurte
// (gateway-ul inchide orice conexiune dupa CONN_MAX_MS).
// Protocol binar pe RX (little endian), payload-ul (blob) e opac pentru
// gateway:
//   0x01 LOC    gid(8) mid(4) blob(<=48)    salveaza locatia + raspuns
//   0x02 FOCUS  gid(8) mid(4) tinta(4)      cere update rapid de la tinta +
//   raspuns
//   0x03 SIGHT  n(1..3) {gid(8) mid(4) rssi(1) varsta_s(2)}*n blob_releu(<=47)
//               releu: "am auzit membrul mid din grupul gid"; fiecare
//               observatie merge la casa grupului ei, salvata cu blob =
//               rssi | blob_releu si marcata prin releu (bitul 7 din len in
//               0x81). O locatie mai noua (directa) are prioritate.
//               Raspuns: 0x83 acceptate(1).
// Raspuns pe TX (notify; partile se impart dupa MTU-ul negociat, cel mult
// MTU-3 octeti pe notificare; la MTU 247 ~4 membri cu blob de 46 B / parte):
//   0x81 MEMBRI part(1) ultim(1) focusSec(2) n(1) {mid(4) varstaSec(2) len(1)
//   blob}*n
//        focusSec > 0: cineva din grup te urmareste, trimite des inca focusSec
//        secunde
//   0x82 EROARE cod(1): 1 casa inaccesibila, 2 timeout, 3 cadru invalid, 4
//   ocupat
// Advertising (la 100 ms): serviciul NUS + manufacturer data {0xFFFF, id(2),
// putere dBm(1), incarcare(1)}.
// Scan response: numele FestGW-XXXX + (daca e setata) pozitia gateway-ului ca
// service data UUID16 0xFFF0: lat(int32, grade*1e7) lon(int32, grade*1e7)
// h(uint8, decimetri) versiuneHarta(uint8). Telefonul o citeste la scanare
// (scanare activa), fara conectare, si o foloseste la localizarea dupa RSSI.
//
// Mod text, pentru teste (nRF Connect -> UART, sau Serial Monitor):
//   <grup>: textul QR (festmesh:g1:<cheie>[:nume]) sau doar cheia base64url
//   (43 car.) -> acelasi grup ca telefonul; altfel un nume (doar Serial)
//   L <grup> <nume> <text>      trimite "locatia" <text> la casa grupului
//   F <grup> <nume> <prieten>   mod focus pe <prieten>
//   S [grup]                    stare: vecini, ETX, rute (+ casa grupului)
//   H <hex>                     cadru binar scris ca text (ex. H 0172B6...),
//                               raspuns binar ca la telefon; pentru teste
//   P <lat> <lon> [h_m]         seteaza pozitia gateway-ului (salvata in NVS)
//   P sterge                    sterge pozitia;  P  -> afiseaza pozitia
//   M <n>                       versiunea hartii anuntata (0..255)
//                               Prin BLE, P si M cer PIN-ul: P <pin> <lat> ...
//   X <id>                      (doar Serial) ignora nodul <id> (hex):
//   simuleaza
//                               ca e in afara razei, pentru test multi-hop pe
//                               birou

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#include <stdarg.h>
#include <stddef.h>

#ifndef ESPNOW_MBPS
#define ESPNOW_MBPS 24  // 1 = implicit ESP-NOW; 6/9/12/18/24/36/48/54 = 802.11g
#endif
#ifndef ESPNOW_CHANNEL
#define ESPNOW_CHANNEL 1
#endif
#ifndef LED_PIN
#define LED_PIN 2
#endif
#ifndef LED_ACTIVE_LOW
#define LED_ACTIVE_LOW 0
#endif
#ifndef BLE_TX_DBM
#define BLE_TX_DBM 9
#endif
#ifndef ADMIN_PIN
#define ADMIN_PIN "1234"
#endif
#define POS_UUID16 0xFFF0 // service data cu pozitia gateway-ului (valoare de test)
#define ADV_ITVL_UNITS 160 // 160 * 0.625 ms = 100 ms

#define NUS_SVC "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
#define NUS_RX "6E400002-B5A3-F393-E0A9-E50E24DCCA9E" // telefon -> GW (write)
#define NUS_TX "6E400003-B5A3-F393-E0A9-E50E24DCCA9E" // GW -> telefon (notify)

// ---------------------------------------------------------------------------
// Parametri
// ---------------------------------------------------------------------------
static const uint32_t HELLO_MS = 2500;
static const uint32_t HELLO_JITTER_MS = 300;
static const uint32_t NBR_DEAD_MS = 10000;
static const int ETX_WINDOW = 10; // cate HELLO-uri intra in calculul ETX
static const float LINK_MIN_Q =
    0.1f; // df*dr minim pentru o legatura (ETX <= 10)
static const uint32_t LSA_MIN_GAP_MS = 2000;   // intre doua LSA-uri proprii
static const uint32_t LSA_SOFT_GAP_MS = 10000; // pentru schimbari mici de cost
static const uint32_t LSA_REFRESH_MS = 180000;
static const uint32_t LSA_MAX_AGE_MS = 600000;
static const uint8_t DATA_TTL = 32;
static const int VNODES = 16;

static const uint32_t ENTRY_TTL_MS =
    180000; // locatie nereimprospatata -> stearsa
static const uint32_t FOCUS_MS = 120000;
static const uint32_t REQ_TIMEOUT_MS = 3000;
static const uint32_t CONN_MAX_MS = 10000;

static const int MAX_NBR = 12; // + broadcast = 13 peeri ESP-NOW (limita e 20)
static const int MAX_NODES = 64;
static const int MAX_ENTRIES = 128;
static const int MAX_PENDING = 8;
static const size_t MAX_BLOB = 48;
static const size_t FRAME_MAX = 250; // ESP-NOW v1
static const uint8_t MAGIC = 0xFE;
static const uint16_t CONN_SERIAL = 0xFFFF; // "telefonul" din Serial Monitor

// ---------------------------------------------------------------------------
// Cadre ESP-NOW
// ---------------------------------------------------------------------------
enum : uint8_t { T_HELLO = 1, T_LSA = 2, T_DATA = 3 };
enum : uint8_t { K_LOC = 1, K_FOCUS = 2, K_REPLY = 3, K_SIGHT = 4 };
static const uint8_t LEN_RELAY = 0x80; // bitul 7 din len in 0x81: prin releu
static const int SIGHT_MAX = 3;        // observatii intr-un 0x03
static const size_t SIGHT_ENT = 15;    // gid(8) mid(4) rssi(1) varsta(2)

#pragma pack(push, 1)
struct HelloHdr {
  uint8_t magic, type;
  uint16_t id, seq;
  uint8_t n;
};
struct HelloEnt {
  uint16_t id;
  uint8_t q; // cat de bine aud HELLO-urile acestui vecin, 0..255
};
struct LsaHdr {
  uint8_t magic, type;
  uint16_t origin;
  uint32_t seq;
  uint8_t n;
};
struct LsaEnt {
  uint16_t id, cost; // cost = ETX * 10
};
struct DataHdr {
  uint8_t magic, type;
  uint16_t src, dst;
  uint8_t ttl, kind;
};
struct LocMsg { // K_LOC / K_FOCUS
  uint16_t req;
  uint64_t gid;
  uint32_t mid, target;
  uint8_t len;
  uint8_t blob[MAX_BLOB];
};
struct ReplyHdr { // K_REPLY
  uint16_t req;
  uint64_t gid;
  uint8_t part, last;
  uint16_t focusSec;
  uint8_t n;
};
struct ReplyEnt {
  uint32_t mid;
  uint16_t age;
  uint8_t len; // urmeaza blob[len]
};
#pragma pack(pop)
static const size_t LOC_HDR = offsetof(LocMsg, blob);
static_assert(sizeof(HelloHdr) + MAX_NBR * sizeof(HelloEnt) <= FRAME_MAX,
              "HELLO");
static_assert(sizeof(LsaHdr) + MAX_NBR * sizeof(LsaEnt) <= FRAME_MAX, "LSA");
static_assert(sizeof(DataHdr) + sizeof(LocMsg) <= FRAME_MAX, "LOC");

struct NowItem {
  uint8_t mac[6];
  int8_t rssi;
  uint8_t len;
  uint8_t buf[FRAME_MAX];
};

enum : uint8_t { EV_CONN, EV_DISC, EV_WRITE };
struct BleEvt {
  uint8_t kind;
  uint16_t conn;
  uint8_t len;
  uint8_t data[244];
};

// ---------------------------------------------------------------------------
// Stare
// ---------------------------------------------------------------------------
static QueueHandle_t nowQ, bleQ;
static uint8_t myMac[6];
static uint16_t myId;
static char myName[16];
static uint32_t bootCount;
static const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

struct Nbr {
  bool used, linked;
  uint16_t id;
  uint8_t mac[6];
  uint16_t firstSeq, lastSeq;
  uint32_t mask; // bit 0 = ultimul HELLO primit, bit i = HELLO-ul lastSeq-i
  uint32_t lastMs;
  uint8_t df;       // cat de bine ne aude el (din HELLO-ul lui), 0..255
  uint16_t cost;    // ETX * 10, curent
  uint16_t lsaCost; // costul anuntat in ultimul nostru LSA
  int8_t rssi;
  int syncIdx; // >= 0: ii trimitem baza de LSA-uri, intrare cu intrare
};
static Nbr nbrs[MAX_NBR];

struct Lsa {
  bool used;
  uint16_t origin;
  uint32_t seq;
  uint32_t rxMs;
  uint8_t n;
  LsaEnt l[MAX_NBR];
};
static Lsa db[MAX_NODES];

struct Route {
  uint16_t id, via, cost;
  uint8_t hops;
};
static Route routes[MAX_NODES];
static int nRoutes = 0;

struct VNode {
  uint32_t h;
  uint16_t id;
};
static VNode ring[MAX_NODES * VNODES];
static int ringLen = 0;

struct Entry { // rolul de casa
  bool used;
  uint64_t gid;
  uint32_t mid;
  uint32_t ts;
  uint32_t focusUntil; // 0 = fara focus
  bool relay;          // locatie raportata prin releu (blob = rssi | blob_releu)
  uint8_t len;
  uint8_t blob[MAX_BLOB];
};
static Entry entries[MAX_ENTRIES];

struct Pend { // cereri ale telefoanelor conectate aici, in asteptarea casei
  bool used, text;
  uint16_t req, conn;
  uint32_t deadline;
  uint8_t got;
  uint8_t outPart; // numarul urmatoarei parti 0x81 trimise telefonului
};
static Pend pend[MAX_PENDING];

struct Conn {
  bool used;
  uint16_t h;
  uint32_t sinceMs;
};
static Conn conns[NIMBLE_MAX_CONNECTIONS];

static NimBLEServer *server;
static NimBLECharacteristic *txChar;

static bool topoDirty = true, lsaUrgent = false, lsaSoft = false;
static uint32_t lastLsaMs = 0, lsaCounter = 0;
static uint16_t helloSeq = 0, reqCounter = 0;
static uint16_t reqCur = 0, reqPrev = 0;
static uint32_t reqBucketMs = 0;
static uint16_t blocked[8];

// Pozitia gateway-ului (pentru localizarea telefoanelor dupa RSSI)
static bool posSet = false;
static int32_t posLat = 0, posLon = 0; // grade * 1e7
static uint8_t posH = 0;               // decimetri
static uint8_t mapVer = 0;

// ---------------------------------------------------------------------------
// Utilitare
// ---------------------------------------------------------------------------
static void logf(const char *fmt, ...) {
  char m[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(m, sizeof(m), fmt, ap);
  va_end(ap);
  Serial.printf("[%7lu] %s\n", (unsigned long)millis(), m);
}

static uint32_t fnv32(const void *d, size_t n) {
  const uint8_t *p = (const uint8_t *)d;
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++)
    h = (h ^ p[i]) * 16777619u;
  return h;
}
// gid pentru modul text, la fel ca aplicatia (GroupKey.kt):
//   QR = "festmesh:g1:<cheie 32 B, base64url fara padding, 43 car.>[:<nume>]"
//   gid = SHA-256(cei 32 B decodati)[0..8]   (numele nu intra in gid)
// <grup> poate fi textul QR intreg sau doar cele 43 de caractere ale cheii.
// Altfel (nume obisnuit, pentru demo din Serial): SHA-256 pe octetii textului.
// Cei 8 B se pun in uint64_t exact cum ii primeste handleBin() de la telefon.
static bool qrKey(const char *s, uint8_t key[32]) {
  static const char PFX[] = "festmesh:g1:";
  if (!strncmp(s, PFX, sizeof(PFX) - 1))
    s += sizeof(PFX) - 1;
  const char *end = strchr(s, ':');
  size_t n = end ? (size_t)(end - s) : strlen(s);
  if (n != 43)
    return false;
  unsigned char b64[45];
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (c == '-')
      c = '+';
    else if (c == '_')
      c = '/';
    else if (!isalnum((unsigned char)c))
      return false;
    b64[i] = c;
  }
  b64[43] = '=';
  b64[44] = 0;
  size_t olen = 0;
  return mbedtls_base64_decode(key, 32, &olen, b64, 44) == 0 && olen == 32;
}
static uint64_t groupGid(const char *s) {
  uint8_t key[32], h[32];
  if (qrKey(s, key))
    mbedtls_sha256(key, 32, h, 0);
  else
    mbedtls_sha256((const uint8_t *)s, strlen(s), h, 0);
  uint64_t gid;
  memcpy(&gid, h, 8);
  return gid;
}

static uint32_t ledOffAt = 0;
static bool ledOn = false;
static void ledWrite(bool on) {
  digitalWrite(LED_PIN, (on ^ (LED_ACTIVE_LOW != 0)) ? HIGH : LOW);
  ledOn = on;
}
static void blink(uint32_t ms) {
  uint32_t off = millis() + ms;
  if (ledOn && (int32_t)(ledOffAt - off) > 0)
    return;
  ledWrite(true);
  ledOffAt = off;
}

// Text catre un telefon (sau Serial)
static void tell(uint16_t conn, const char *fmt, ...) {
  char m[200];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(m, sizeof(m), fmt, ap);
  va_end(ap);
  if (n < 0)
    return;
  if (n > (int)sizeof(m) - 1)
    n = sizeof(m) - 1;
  if (conn == CONN_SERIAL)
    Serial.printf("  > %s\n", m);
  else
    txChar->notify((const uint8_t *)m, n, conn);
}

static void sendErr(uint16_t conn, bool text, uint8_t code) {
  static const char *msg[] = {"?", "casa grupului e inaccesibila",
                              "casa nu a raspuns", "cadru invalid",
                              "gateway ocupat"};
  if (text) {
    tell(conn, "[%s] eroare: %s", myName, msg[code < 5 ? code : 0]);
  } else if (conn != CONN_SERIAL) {
    uint8_t f[2] = {0x82, code};
    txChar->notify(f, 2, conn);
  }
}

// ---------------------------------------------------------------------------
// ESP-NOW: primire si trimitere
// ---------------------------------------------------------------------------
static void onNowRecv(const esp_now_recv_info_t *info, const uint8_t *d,
                      int len) {
  if (len < 2 || len > (int)FRAME_MAX || d[0] != MAGIC)
    return;
  NowItem it;
  memcpy(it.mac, info->src_addr, 6);
  it.rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
  it.len = len;
  memcpy(it.buf, d, len);
  xQueueSend(nowQ, &it, 0);
}

// Rata PHY ESP-NOW (F5). Implicit 1 Mbps (802.11b) satureaza canalul la scara
// mare (simulari ns-3); la 24 Mbps (802.11g OFDM) un cadru sta ~10x mai putin
// in aer, cu pretul unei raze mai mici (~60-70 m fata de ~100 m in ns-3).
// Se aplica per peer, inclusiv pe peer-ul de broadcast (HELLO, LSA).
// Receptia merge la orice rata, deci placi cu rate diferite se aud intre ele.
static bool espnowRate(wifi_phy_mode_t &mode, wifi_phy_rate_t &rate) {
  mode = WIFI_PHY_MODE_11G;
  switch (ESPNOW_MBPS) {
  case 6: rate = WIFI_PHY_RATE_6M; return true;
  case 9: rate = WIFI_PHY_RATE_9M; return true;
  case 12: rate = WIFI_PHY_RATE_12M; return true;
  case 18: rate = WIFI_PHY_RATE_18M; return true;
  case 24: rate = WIFI_PHY_RATE_24M; return true;
  case 36: rate = WIFI_PHY_RATE_36M; return true;
  case 48: rate = WIFI_PHY_RATE_48M; return true;
  case 54: rate = WIFI_PHY_RATE_54M; return true;
  default: return false;  // 1 sau valoare necunoscuta -> implicit (1 Mbps)
  }
}

static void addPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac))
    return;
  esp_now_peer_info_t p = {};
  memcpy(p.peer_addr, mac, 6);
  p.channel = ESPNOW_CHANNEL;
  p.ifidx = WIFI_IF_STA;
  if (esp_now_add_peer(&p) != ESP_OK)
    return;
  esp_now_rate_config_t rc = {};
  if (espnowRate(rc.phymode, rc.rate)) {
    esp_err_t e = esp_now_set_peer_rate_config(mac, &rc);
    if (e != ESP_OK)
      logf("rata ESP-NOW %d Mbps refuzata (err 0x%x), raman la 1 Mbps",
           ESPNOW_MBPS, e);
  }
}

static bool rawSend(const uint8_t *mac, const void *d, size_t n) {
  esp_err_t e = ESP_FAIL;
  for (int i = 0; i < 5; i++) {
    e = esp_now_send(mac, (const uint8_t *)d, n);
    if (e != ESP_ERR_ESPNOW_NO_MEM)
      break;
    delay(2);
  }
  if (e != ESP_OK)
    logf("esp_now_send: %s", esp_err_to_name(e));
  return e == ESP_OK;
}

static bool isBlocked(const uint8_t *mac) {
  uint16_t id = (mac[4] << 8) | mac[5];
  for (uint16_t b : blocked)
    if (b && b == id)
      return true;
  return false;
}

// ---------------------------------------------------------------------------
// Vecini, HELLO, ETX
// ---------------------------------------------------------------------------
static Nbr *findNbr(uint16_t id) {
  for (auto &n : nbrs)
    if (n.used && n.id == id)
      return &n;
  return nullptr;
}

// dr = fractiunea de HELLO-uri primite de la vecin din ultimele ETX_WINDOW.
// HELLO-urile ratate dupa ultimul primit se numara dupa timp.
static float nbrDr(const Nbr &n, uint32_t now) {
  uint32_t missed = (now - n.lastMs) / (HELLO_MS + HELLO_JITTER_MS);
  uint32_t mask = missed >= 32 ? 0 : n.mask << missed;
  uint32_t window = (uint16_t)(n.lastSeq - n.firstSeq) + 1 + missed;
  if (window > (uint32_t)ETX_WINDOW)
    window = ETX_WINDOW;
  return (float)__builtin_popcount(mask & ((1u << window) - 1)) / window;
}

static void sendHello() {
  uint8_t buf[sizeof(HelloHdr) + MAX_NBR * sizeof(HelloEnt)];
  HelloHdr *h = (HelloHdr *)buf;
  HelloEnt *e = (HelloEnt *)(h + 1);
  h->magic = MAGIC;
  h->type = T_HELLO;
  h->id = myId;
  h->seq = ++helloSeq;
  h->n = 0;
  uint32_t now = millis();
  for (auto &n : nbrs)
    if (n.used) {
      e[h->n].id = n.id;
      e[h->n].q = (uint8_t)lroundf(nbrDr(n, now) * 255);
      h->n++;
    }
  rawSend(BCAST, buf, sizeof(HelloHdr) + h->n * sizeof(HelloEnt));
}

static void onHello(const NowItem &it) {
  if (it.len < sizeof(HelloHdr))
    return;
  HelloHdr h;
  memcpy(&h, it.buf, sizeof(h));
  if (h.n > MAX_NBR || it.len != sizeof(HelloHdr) + h.n * sizeof(HelloEnt) ||
      h.id == myId)
    return;
  uint32_t now = millis();
  Nbr *n = findNbr(h.id);
  if (!n) {
    for (auto &x : nbrs)
      if (!x.used) {
        n = &x;
        break;
      }
    if (!n) {
      logf("tabela de vecini plina, ignor %04X", h.id);
      return;
    }
    memset(n, 0, sizeof(*n));
    n->used = true;
    n->id = h.id;
    memcpy(n->mac, it.mac, 6);
    n->firstSeq = n->lastSeq = h.seq;
    n->mask = 1;
    n->syncIdx = -1;
    addPeer(it.mac);
    logf("vecin nou %04X (rssi %d)", h.id, it.rssi);
  } else {
    uint16_t d = h.seq - n->lastSeq;
    if (d == 0)
      return; // duplicat
    if (d < 32) {
      n->mask = (n->mask << d) | 1;
      n->lastSeq = h.seq;
    } else { // a repornit sau a lipsit mult
      n->firstSeq = n->lastSeq = h.seq;
      n->mask = 1;
    }
  }
  n->lastMs = now;
  n->rssi = it.rssi;
  n->df = 0;
  const HelloEnt *e = (const HelloEnt *)(it.buf + sizeof(HelloHdr));
  for (int i = 0; i < h.n; i++)
    if (e[i].id == myId)
      n->df = e[i].q;
  blink(10);
}

// Recalculeaza starea si costul (ETX) fiecarei legaturi
static void updateLinks(uint32_t now) {
  for (auto &n : nbrs) {
    if (!n.used)
      continue;
    if (now - n.lastMs >= NBR_DEAD_MS) {
      logf("vecin pierdut %04X", n.id);
      if (n.linked)
        lsaUrgent = true;
      esp_now_del_peer(n.mac);
      n.used = false;
      continue;
    }
    float q = nbrDr(n, now) * (n.df / 255.0f);
    bool up = q >= LINK_MIN_Q;
    n.cost = up ? (uint16_t)constrain(lroundf(10.0f / q), 10L, 100L) : 0;
    if (up != n.linked) {
      n.linked = up;
      lsaUrgent = true;
      logf("legatura %04X %s (ETX %.1f)", n.id, up ? "SUS" : "JOS",
           n.cost / 10.0f);
      if (up)
        n.syncIdx = 0; // vecin nou: ii trimitem toata harta
    } else if (up && abs((int)n.cost - (int)n.lsaCost) * 10 > n.lsaCost * 3) {
      lsaSoft = true; // cost schimbat cu peste 30%
    }
  }
}

// ---------------------------------------------------------------------------
// LSA si baza de topologie
// ---------------------------------------------------------------------------
static Lsa *dbFind(uint16_t id) {
  for (auto &l : db)
    if (l.used && l.origin == id)
      return &l;
  return nullptr;
}
static int dbIndex(uint16_t id) {
  for (int i = 0; i < MAX_NODES; i++)
    if (db[i].used && db[i].origin == id)
      return i;
  return -1;
}
static Lsa *dbAlloc() {
  for (auto &l : db)
    if (!l.used)
      return &l;
  return nullptr;
}

static size_t lsaFrame(const Lsa &l, uint8_t *buf) {
  LsaHdr h = {MAGIC, T_LSA, l.origin, l.seq, l.n};
  memcpy(buf, &h, sizeof(h));
  memcpy(buf + sizeof(h), l.l, l.n * sizeof(LsaEnt));
  return sizeof(h) + l.n * sizeof(LsaEnt);
}

static void originateLsa() {
  Lsa *me = dbFind(myId);
  if (!me) {
    me = dbAlloc();
    if (!me)
      return;
  }
  if (++lsaCounter > 0xFFFF) { // secventa = (boot << 16) | contor
    Preferences pr;
    pr.begin("festmesh", false);
    pr.putUInt("boot", ++bootCount);
    pr.end();
    lsaCounter = 1;
  }
  me->used = true;
  me->origin = myId;
  me->seq = (bootCount << 16) | lsaCounter;
  me->rxMs = millis();
  me->n = 0;
  for (auto &n : nbrs)
    if (n.used && n.linked) {
      me->l[me->n++] = {n.id, n.cost};
      n.lsaCost = n.cost;
    }
  uint8_t buf[FRAME_MAX];
  rawSend(BCAST, buf, lsaFrame(*me, buf));
  lastLsaMs = me->rxMs;
  lsaUrgent = lsaSoft = false;
  topoDirty = true;
}

static void onLsa(const NowItem &it) {
  if (it.len < sizeof(LsaHdr))
    return;
  LsaHdr h;
  memcpy(&h, it.buf, sizeof(h));
  if (h.n > MAX_NBR || it.len != sizeof(LsaHdr) + h.n * sizeof(LsaEnt) ||
      h.origin == myId)
    return;
  Lsa *l = dbFind(h.origin);
  if (l && h.seq <= l->seq)
    return; // deja vazut: aici se opreste flooding-ul
  if (!l && !(l = dbAlloc())) {
    logf("baza LSA plina, ignor %04X", h.origin);
    return;
  }
  l->used = true;
  l->origin = h.origin;
  l->seq = h.seq;
  l->rxMs = millis();
  l->n = h.n;
  memcpy(l->l, it.buf + sizeof(LsaHdr), h.n * sizeof(LsaEnt));
  topoDirty = true;
  rawSend(BCAST, it.buf, it.len); // flooding mai departe
}

// Trimite unui vecin nou, cate o intrare pe apel, toata baza de LSA-uri
static void syncStep() {
  for (auto &n : nbrs) {
    if (!n.used || !n.linked || n.syncIdx < 0)
      continue;
    while (n.syncIdx < MAX_NODES && !db[n.syncIdx].used)
      n.syncIdx++;
    if (n.syncIdx >= MAX_NODES) {
      n.syncIdx = -1;
      continue;
    }
    uint8_t buf[FRAME_MAX];
    rawSend(n.mac, buf, lsaFrame(db[n.syncIdx++], buf));
  }
}

// ---------------------------------------------------------------------------
// Dijkstra + inelul de consistent hashing
// ---------------------------------------------------------------------------
static bool lsaLists(const Lsa &a, uint16_t id) {
  for (int i = 0; i < a.n; i++)
    if (a.l[i].id == id)
      return true;
  return false;
}

static int vnodeCmp(const void *a, const void *b) {
  const VNode *x = (const VNode *)a, *y = (const VNode *)b;
  if (x->h != y->h)
    return x->h < y->h ? -1 : 1;
  return (int)x->id - (int)y->id;
}

static void addVnodes(uint16_t id) {
  for (int v = 0; v < VNODES; v++) {
    uint8_t k[3] = {(uint8_t)(id & 0xFF), (uint8_t)(id >> 8), (uint8_t)v};
    ring[ringLen++] = {fnv32(k, 3), id};
  }
}

static void computeRoutes() {
  topoDirty = false;
  const uint32_t INF = 0xFFFFFFFF;
  uint32_t dist[MAX_NODES];
  int16_t first[MAX_NODES];
  uint8_t hops[MAX_NODES];
  bool done[MAX_NODES];
  for (int i = 0; i < MAX_NODES; i++) {
    dist[i] = INF;
    first[i] = -1;
    hops[i] = 0;
    done[i] = false;
  }
  int src = dbIndex(myId);
  if (src >= 0)
    dist[src] = 0;
  while (src >= 0) {
    int u = -1;
    for (int i = 0; i < MAX_NODES; i++)
      if (db[i].used && !done[i] && dist[i] != INF &&
          (u < 0 || dist[i] < dist[u]))
        u = i;
    if (u < 0)
      break;
    done[u] = true;
    for (int k = 0; k < db[u].n; k++) {
      int v = dbIndex(db[u].l[k].id);
      // legatura folosita doar daca e anuntata de ambele capete
      if (v < 0 || done[v] || !lsaLists(db[v], db[u].origin))
        continue;
      uint32_t nd = dist[u] + db[u].l[k].cost;
      int f = u == src ? v : first[u];
      if (nd < dist[v] ||
          (nd == dist[v] && db[f].origin < db[first[v]].origin)) {
        dist[v] = nd;
        first[v] = f;
        hops[v] = hops[u] + 1;
      }
    }
  }

  uint32_t oldSig = 0, newSig = 0;
  for (int i = 0; i < nRoutes; i++)
    oldSig = oldSig * 31 + ((uint32_t)routes[i].id << 16 | routes[i].via);
  nRoutes = 0;
  ringLen = 0;
  addVnodes(myId);
  for (int i = 0; i < MAX_NODES; i++)
    if (i != src && db[i].used && dist[i] != INF) {
      routes[nRoutes++] = {db[i].origin, db[first[i]].origin,
                           (uint16_t)min(dist[i], (uint32_t)0xFFFF), hops[i]};
      newSig =
          newSig * 31 + ((uint32_t)db[i].origin << 16 | db[first[i]].origin);
      addVnodes(db[i].origin);
    }
  qsort(ring, ringLen, sizeof(VNode), vnodeCmp);

  if (newSig != oldSig) {
    logf("rute: %d noduri accesibile (+ eu)", nRoutes);
    for (int i = 0; i < nRoutes; i++)
      logf("  %04X via %04X, ETX %.1f, %d hop", routes[i].id, routes[i].via,
           routes[i].cost / 10.0f, routes[i].hops);
  }
}

static const Route *findRoute(uint16_t id) {
  for (int i = 0; i < nRoutes; i++)
    if (routes[i].id == id)
      return &routes[i];
  return nullptr;
}

// casa(grup) = primul nod virtual de pe inel cu hash >= hash(grup)
static uint16_t homeOf(uint64_t gid) {
  uint32_t gh = fnv32(&gid, sizeof(gid));
  int lo = 0, hi = ringLen;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    if (ring[mid].h < gh)
      lo = mid + 1;
    else
      hi = mid;
  }
  return ring[lo == ringLen ? 0 : lo].id;
}

// ---------------------------------------------------------------------------
// DATA: unicast hop cu hop
// ---------------------------------------------------------------------------
static void deliverData(const uint8_t *f, size_t len);

static bool forwardData(uint8_t *f, size_t len) {
  DataHdr h;
  memcpy(&h, f, sizeof(h));
  if (h.dst == myId) {
    deliverData(f, len);
    return true;
  }
  const Route *r = findRoute(h.dst);
  Nbr *n = r ? findNbr(r->via) : nullptr;
  if (!n || !n->linked) {
    logf("DATA %04X -> %04X: fara ruta", h.src, h.dst);
    return false;
  }
  return rawSend(n->mac, f, len);
}

static bool sendData(uint16_t dst, uint8_t kind, const void *body,
                     size_t blen) {
  uint8_t f[FRAME_MAX];
  DataHdr h = {MAGIC, T_DATA, myId, dst, DATA_TTL, kind};
  memcpy(f, &h, sizeof(h));
  memcpy(f + sizeof(h), body, blen);
  return forwardData(f, sizeof(h) + blen);
}

static void onData(NowItem &it) {
  if (it.len < sizeof(DataHdr))
    return;
  DataHdr h;
  memcpy(&h, it.buf, sizeof(h));
  if (h.dst != myId) {
    if (h.ttl <= 1) {
      logf("DATA %04X -> %04X: TTL expirat", h.src, h.dst);
      return;
    }
    it.buf[offsetof(DataHdr, ttl)] = h.ttl - 1;
    logf("releu DATA %04X -> %04X", h.src, h.dst);
    blink(60);
  }
  forwardData(it.buf, it.len);
}

// ---------------------------------------------------------------------------
// Rolul de casa: locatiile grupurilor (soft state)
// ---------------------------------------------------------------------------
static Entry *entryFind(uint64_t gid, uint32_t mid) {
  for (auto &e : entries)
    if (e.used && e.gid == gid && e.mid == mid)
      return &e;
  return nullptr;
}

static Entry *entryUpsert(uint64_t gid, uint32_t mid) {
  Entry *e = entryFind(gid, mid);
  if (e)
    return e;
  Entry *oldest = &entries[0];
  for (auto &x : entries) {
    if (!x.used) {
      oldest = &x;
      break;
    }
    if ((int32_t)(x.ts - oldest->ts) < 0)
      oldest = &x;
  }
  memset(oldest, 0, sizeof(*oldest));
  oldest->used = true;
  oldest->gid = gid;
  oldest->mid = mid;
  oldest->ts = millis();
  return oldest;
}

static bool focusActive(const Entry *e, uint32_t now) {
  return e && e->focusUntil && (int32_t)(e->focusUntil - now) > 0;
}

static void homeHandle(uint16_t src, uint8_t kind, const LocMsg &m) {
  uint32_t now = millis();
  if (homeOf(m.gid) != myId)
    logf("CASA: primesc grupul %08lX dar inelul meu zice %04X (topologie in "
         "schimbare)",
         (unsigned long)m.gid, homeOf(m.gid));
  if (kind == K_SIGHT) {
    // Observatie prin releu: membrul m.mid a fost auzit acum m.target secunde
    // de un alt telefon. Blob = rssi(1) | blob_releu. Fara raspuns.
    uint32_t ageMs = min(m.target, (uint32_t)(ENTRY_TTL_MS / 1000)) * 1000;
    uint32_t obsTs = now - ageMs;
    Entry *e = entryFind(m.gid, m.mid);
    // o locatie mai noua (directa sau prin alt releu) are prioritate
    if (e && e->len && (int32_t)(e->ts - obsTs) >= 0) {
      logf("CASA: releu pentru %08lX ignorat (am o locatie mai noua)",
           (unsigned long)m.mid);
      return;
    }
    e = entryUpsert(m.gid, m.mid);
    e->ts = obsTs;
    e->relay = true;
    e->len = m.len;
    memcpy(e->blob, m.blob, m.len);
    logf("CASA: %08lX vazut prin releu (rssi %d, acum %lus) de la %04X",
         (unsigned long)m.mid, (int8_t)m.blob[0], (unsigned long)m.target, src);
    return;
  }
  if (kind == K_LOC) {
    Entry *e = entryUpsert(m.gid, m.mid);
    e->ts = now;
    e->relay = false;
    e->len = m.len;
    memcpy(e->blob, m.blob, m.len);
  } else {
    Entry *t = entryUpsert(m.gid, m.target);
    t->focusUntil = (now + FOCUS_MS) | 1; // 0 inseamna "fara focus"
    logf("CASA: focus pe %08lX", (unsigned long)m.target);
  }

  // Raspuns: locatiile celorlalti membri, in una sau mai multe parti
  uint8_t body[FRAME_MAX - sizeof(DataHdr)];
  ReplyHdr rh = {};
  rh.req = m.req;
  rh.gid = m.gid;
  Entry *me = entryFind(m.gid, m.mid);
  rh.focusSec = focusActive(me, now) ? (me->focusUntil - now) / 1000 + 1 : 0;
  size_t off = sizeof(ReplyHdr);
  int total = 0;
  for (auto &e : entries) {
    if (!e.used || e.gid != m.gid || e.mid == m.mid || e.len == 0)
      continue;
    size_t need = sizeof(ReplyEnt) + e.len;
    if (off + need > sizeof(body)) {
      memcpy(body, &rh, sizeof(rh));
      sendData(src, K_REPLY, body, off);
      rh.part++;
      rh.n = 0;
      off = sizeof(ReplyHdr);
    }
    ReplyEnt re = {e.mid, (uint16_t)min((now - e.ts) / 1000, (uint32_t)0xFFFF),
                   (uint8_t)(e.len | (e.relay ? LEN_RELAY : 0))};
    memcpy(body + off, &re, sizeof(re));
    memcpy(body + off + sizeof(re), e.blob, e.len);
    off += need;
    rh.n++;
    total++;
  }
  rh.last = 1;
  memcpy(body, &rh, sizeof(rh));
  sendData(src, K_REPLY, body, off);
  logf("CASA: %s grup %08lX de la %04X -> %d locatii",
       kind == K_LOC ? "LOC" : "FOCUS", (unsigned long)m.gid, src, total);
}

// ---------------------------------------------------------------------------
// Cereri ale telefoanelor conectate la acest gateway
// ---------------------------------------------------------------------------
static Pend *pendFind(uint16_t req) {
  for (auto &p : pend)
    if (p.used && p.req == req)
      return &p;
  return nullptr;
}

// Notificare cu reincercare: coada NimBLE se poate umple la mai multe parti la
// rand (mai ales la MTU mic, cand sunt mai multe parti).
static bool notifyRetry(uint16_t conn, const uint8_t *d, size_t n) {
  for (int i = 0; i < 5; i++) {
    if (txChar->notify(d, n, conn))
      return true;
    delay(10);
  }
  logf("notify esuat catre conexiunea %u (%u B)", conn, (unsigned)n);
  return false;
}

// F6: o parte de la casa (dimensionata pentru ESP-NOW, ~227 B de intrari) e
// reimpartita dupa MTU-ul negociat de telefon: fiecare notificare are cel mult
// MTU - 3 octeti (6 B antet 0x81 + intrari intregi). Partile se renumeroteaza
// local; ultim = 1 doar pe ultima bucata a ultimei parti de la casa. Formatul
// 0x81 nu se schimba: telefonul aduna oricum pana la ultim = 1.
static void sendMembers(Pend &p, const ReplyHdr &rh, const uint8_t *ents,
                        size_t elen) {
  uint16_t mtu = server->getPeerMTU(p.conn);
  size_t maxPay = mtu > 3 ? mtu - 3 : 20;
  if (maxPay > 244)
    maxPay = 244;
  uint8_t out[256];
  size_t off = 6;
  uint8_t n = 0;
  auto flush = [&](bool last) {
    out[0] = 0x81;
    out[1] = p.outPart++;
    out[2] = last;
    memcpy(out + 3, &rh.focusSec, 2);
    out[5] = n;
    notifyRetry(p.conn, out, off);
    off = 6;
    n = 0;
  };
  size_t i = 0;
  for (int k = 0; k < rh.n; k++) {
    size_t need =
        sizeof(ReplyEnt) + (ents[i + offsetof(ReplyEnt, len)] & ~LEN_RELAY);
    if (6 + need > maxPay) {
      logf("MTU %u prea mic pentru o intrare de %u B, o sar", mtu,
           (unsigned)need);
      i += need;
      continue;
    }
    if (off + need > maxPay)
      flush(false);
    memcpy(out + off, ents + i, need);
    off += need;
    n++;
    i += need;
  }
  // ultima bucata: se trimite si goala daca e ultima parte (telefonul primeste
  // mereu ultim = 1); bucatile goale din mijloc nu se trimit
  if (n || rh.last)
    flush(rh.last);
}

static void onReply(const uint8_t *b, size_t blen) {
  if (blen < sizeof(ReplyHdr))
    return;
  ReplyHdr rh;
  memcpy(&rh, b, sizeof(rh));
  Pend *p = pendFind(rh.req);
  if (!p) {
    logf("raspuns %u sosit prea tarziu", rh.req);
    return;
  }
  // verificam intrarile
  size_t off = sizeof(ReplyHdr);
  for (int i = 0; i < rh.n; i++) {
    ReplyEnt re;
    if (off + sizeof(re) > blen)
      return;
    memcpy(&re, b + off, sizeof(re));
    bool relay = re.len & LEN_RELAY;
    uint8_t rl = re.len & ~LEN_RELAY;
    if (rl > MAX_BLOB || off + sizeof(re) + rl > blen)
      return;
    if (p->text) {
      const uint8_t *bb = b + off + sizeof(re);
      if (relay && rl >= 1)
        tell(p->conn, "%08lX prin releu, rssi %d: %.*s (acum %us)",
             (unsigned long)re.mid, (int8_t)bb[0], rl - 1, bb + 1, re.age);
      else
        tell(p->conn, "%.*s (acum %us)", rl, bb, re.age);
    }
    off += sizeof(re) + rl;
  }
  p->got += rh.n;
  if (p->text) {
    if (rh.last) {
      if (rh.focusSec)
        tell(p->conn, "[%s] %u prieteni | FOCUS: trimite des inca %us", myName,
             p->got, rh.focusSec);
      else
        tell(p->conn, "[%s] %u prieteni", myName, p->got);
    }
  } else if (p->conn != CONN_SERIAL) {
    sendMembers(*p, rh, b + sizeof(ReplyHdr), off - sizeof(ReplyHdr));
  }
  if (rh.last)
    p->used = false;
}

static void deliverData(const uint8_t *f, size_t len) {
  DataHdr h;
  memcpy(&h, f, sizeof(h));
  const uint8_t *b = f + sizeof(h);
  size_t blen = len - sizeof(h);
  if (h.kind == K_LOC || h.kind == K_FOCUS || h.kind == K_SIGHT) {
    LocMsg m;
    if (blen < LOC_HDR || blen > sizeof(m))
      return;
    memcpy(&m, b, blen);
    if (m.len > MAX_BLOB || LOC_HDR + m.len != blen)
      return;
    blink(150);
    homeHandle(h.src, h.kind, m);
  } else if (h.kind == K_REPLY) {
    blink(150);
    onReply(b, blen);
  }
}

static void startReq(uint16_t conn, bool text, uint8_t kind, uint64_t gid,
                     uint32_t mid, uint32_t target, const uint8_t *blob,
                     size_t blen) {
  reqCur++;
  Pend *p = nullptr;
  for (auto &x : pend)
    if (!x.used) {
      p = &x;
      break;
    }
  if (!p) {
    sendErr(conn, text, 4);
    return;
  }
  if (++reqCounter == 0)
    reqCounter = 1;
  *p = {true, text, reqCounter, conn, millis() + REQ_TIMEOUT_MS, 0};

  uint16_t home = homeOf(gid);
  const Route *r = findRoute(home);
  if (text) {
    if (home == myId)
      tell(conn, "[%s] casa grupului: chiar eu", myName);
    else if (r)
      tell(conn, "[%s] casa grupului: %04X (%d hop, via %04X)", myName, home,
           r->hops, r->via);
  }
  LocMsg m = {};
  m.req = p->req;
  m.gid = gid;
  m.mid = mid;
  m.target = target;
  m.len = blen;
  if (blen)
    memcpy(m.blob, blob, blen);
  logf("cerere %u %s grup %08lX -> casa %04X", p->req,
       kind == K_LOC ? "LOC" : "FOCUS", (unsigned long)gid, home);
  if (!sendData(home, kind, &m, LOC_HDR + blen)) {
    p->used = false;
    sendErr(conn, text, 1);
  }
}

// ---------------------------------------------------------------------------
// Comenzi: binar (aplicatia) si text (teste)
// ---------------------------------------------------------------------------
// 0x03 SIGHT: 0x03 | n | n x {gid(8) mid(4) rssi(int8) varsta(uint16)} |
// blob_releu(0..47). Fiecare observatie pleaca (DATA K_SIGHT, fara raspuns)
// spre casa grupului observat, cu blob = rssi | blob_releu.
// Raspuns imediat: 0x83 | cate observatii au plecat spre casa lor.
static void handleSight(uint16_t conn, const uint8_t *d, size_t len) {
  uint8_t n = len >= 2 ? d[1] : 0;
  size_t hdr = 2 + (size_t)n * SIGHT_ENT;
  if (n < 1 || n > SIGHT_MAX || len < hdr || len - hdr > MAX_BLOB - 1) {
    sendErr(conn, false, 3);
    return;
  }
  const uint8_t *rblob = d + hdr;
  size_t rlen = len - hdr;
  uint8_t ok = 0;
  for (int i = 0; i < n; i++) {
    const uint8_t *e = d + 2 + i * SIGHT_ENT;
    LocMsg m = {};
    uint16_t age;
    memcpy(&m.gid, e, 8);
    memcpy(&m.mid, e + 8, 4);
    memcpy(&age, e + 13, 2);
    m.target = age; // la K_SIGHT, target = varsta observatiei in secunde
    m.blob[0] = e[12]; // rssi
    memcpy(m.blob + 1, rblob, rlen);
    m.len = 1 + rlen;
    uint16_t home = homeOf(m.gid);
    logf("SIGHT %08lX/%08lX rssi %d acum %us -> casa %04X",
         (unsigned long)m.gid, (unsigned long)m.mid, (int8_t)e[12], age, home);
    if (sendData(home, K_SIGHT, &m, LOC_HDR + m.len))
      ok++;
  }
  uint8_t r[2] = {0x83, ok};
  if (conn != CONN_SERIAL)
    notifyRetry(conn, r, 2);
  else
    tell(conn, "[%s] SIGHT: %u din %u observatii trimise", myName, ok, n);
}

static void handleBin(uint16_t conn, const uint8_t *d, size_t len) {
  uint64_t gid;
  uint32_t mid, target;
  if (d[0] == 0x03) {
    handleSight(conn, d, len);
    return;
  }
  if (d[0] == 0x01 && len >= 13 && len - 13 <= MAX_BLOB) {
    memcpy(&gid, d + 1, 8);
    memcpy(&mid, d + 9, 4);
    startReq(conn, false, K_LOC, gid, mid, 0, d + 13, len - 13);
  } else if (d[0] == 0x02 && len == 17) {
    memcpy(&gid, d + 1, 8);
    memcpy(&mid, d + 9, 4);
    memcpy(&target, d + 13, 4);
    startReq(conn, false, K_FOCUS, gid, mid, target, nullptr, 0);
  } else {
    sendErr(conn, false, 3);
  }
}

static void status(uint16_t conn, const char *grp) {
  uint32_t now = millis();
  wifi_phy_mode_t m;
  wifi_phy_rate_t r;
  tell(conn, "[%s] boot #%lu, canal %d, ESP-NOW %d Mbps, BLE %d/%d", myName,
       (unsigned long)bootCount, ESPNOW_CHANNEL, espnowRate(m, r) ? ESPNOW_MBPS : 1,
       server->getConnectedCount(),
       NIMBLE_MAX_CONNECTIONS);
  for (auto &n : nbrs)
    if (n.used)
      tell(conn, "vecin %04X %s ETX %.1f (il aud %d%%, ma aude %d%%) rssi %d",
           n.id, n.linked ? "OK" : "--", n.cost / 10.0f,
           (int)lroundf(nbrDr(n, now) * 100), n.df * 100 / 255, n.rssi);
  for (int i = 0; i < nRoutes; i++)
    tell(conn, "ruta %04X via %04X, ETX %.1f, %d hop", routes[i].id,
         routes[i].via, routes[i].cost / 10.0f, routes[i].hops);
  tell(conn, "inel: %d gateway-uri", nRoutes + 1);
  if (posSet)
    tell(conn, "pozitie: %.7f %.7f, h %.1f m, harta v%u", posLat / 1e7,
         posLon / 1e7, posH / 10.0f, mapVer);
  else
    tell(conn, "pozitie: nesetata (P <lat> <lon> [h_m])");
  if (grp && *grp) {
    uint64_t g = groupGid(grp);
    uint8_t b[8];
    memcpy(b, &g, 8);
    tell(conn, "grupul '%s': gid %02x%02x%02x%02x%02x%02x%02x%02x, casa %04X",
         grp, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], homeOf(g));
  }
  for (uint16_t b : blocked)
    if (b)
      tell(conn, "ignor nodul %04X (X %04X ca sa anulezi)", b, b);
}

static void refreshAdv();

static void savePos() {
  Preferences pr;
  pr.begin("festmesh", false);
  pr.putBool("pos", posSet);
  pr.putInt("lat", posLat);
  pr.putInt("lon", posLon);
  pr.putUChar("h", posH);
  pr.putUChar("mapv", mapVer);
  pr.end();
  refreshAdv();
}

// Prin BLE, comenzile de configurare cer PIN-ul ca prim argument.
// Intoarce restul argumentelor sau nullptr daca PIN-ul lipseste / e gresit.
static char *checkPin(uint16_t conn, char *arg) {
  if (conn == CONN_SERIAL)
    return arg;
  char pin[24];
  int n = 0;
  if (sscanf(arg, "%23s %n", pin, &n) < 1 || strcmp(pin, ADMIN_PIN) != 0) {
    tell(conn, "[%s] PIN gresit", myName);
    return nullptr;
  }
  return arg + n;
}

static void cmdPos(uint16_t conn, char *arg) {
  if (conn != CONN_SERIAL && !*arg) { // doar citire: fara PIN
    status(conn, nullptr);
    return;
  }
  if (!(arg = checkPin(conn, arg)))
    return;
  if (!*arg) {
    tell(conn, posSet ? "pozitie: %.7f %.7f, h %.1f m" : "pozitie: nesetata",
         posLat / 1e7, posLon / 1e7, posH / 10.0f);
    return;
  }
  if (strncmp(arg, "sterge", 6) == 0) {
    posSet = false;
    savePos();
    tell(conn, "[%s] pozitie stearsa", myName);
    return;
  }
  double lat, lon, h = 0;
  int k = sscanf(arg, "%lf %lf %lf", &lat, &lon, &h);
  if (k < 2 || lat < -90 || lat > 90 || lon < -180 || lon > 180 || h < 0 ||
      h > 25.5) {
    tell(conn, "folosire: P <lat> <lon> [h_m 0..25.5], ex. P 44.4351234 "
               "26.1023456 3.5");
    return;
  }
  posLat = (int32_t)llround(lat * 1e7);
  posLon = (int32_t)llround(lon * 1e7);
  posH = (uint8_t)lround(h * 10);
  posSet = true;
  savePos();
  tell(conn, "[%s] pozitie salvata: %.7f %.7f, h %.1f m", myName, posLat / 1e7,
       posLon / 1e7, posH / 10.0f);
  logf("pozitie setata: %.7f %.7f h %.1f", posLat / 1e7, posLon / 1e7,
       posH / 10.0f);
}

static void cmdMap(uint16_t conn, char *arg) {
  if (!(arg = checkPin(conn, arg)))
    return;
  int v;
  if (sscanf(arg, "%d", &v) != 1 || v < 0 || v > 255) {
    tell(conn, "folosire: M <versiune 0..255>");
    return;
  }
  mapVer = v;
  savePos();
  tell(conn, "[%s] versiune harta: %u", myName, mapVer);
}

static void handleText(uint16_t conn, char *s) {
  while (*s == ' ')
    s++;
  for (int i = strlen(s) - 1;
       i >= 0 && (s[i] == '\r' || s[i] == '\n' || s[i] == ' '); i--)
    s[i] = 0;
  char c = toupper(s[0]);
  char *arg = s[0] ? s + 1 : s;
  while (*arg == ' ')
    arg++;

  char grp[128], nume[32], prieten[32];
  int pos = 0;
  if (c == 'L') {
    if (sscanf(arg, "%127s %31s %n", grp, nume, &pos) < 2) {
      tell(conn, "folosire: L <grup> <nume> <text>");
      return;
    }
    char blob[MAX_BLOB + 1];
    int bl = snprintf(blob, sizeof(blob), "%s: %s", nume, arg + pos);
    if (bl > (int)MAX_BLOB)
      bl = MAX_BLOB;
    startReq(conn, true, K_LOC, groupGid(grp), fnv32(nume, strlen(nume)), 0,
             (const uint8_t *)blob, bl);
  } else if (c == 'F') {
    if (sscanf(arg, "%127s %31s %31s", grp, nume, prieten) != 3) {
      tell(conn, "folosire: F <grup> <nume> <prieten>");
      return;
    }
    startReq(conn, true, K_FOCUS, groupGid(grp), fnv32(nume, strlen(nume)),
             fnv32(prieten, strlen(prieten)), nullptr, 0);
  } else if (c == 'H') {
    // test: cadru binar scris ca hex, pentru terminale care trimit doar text
    // (ex. "H 0172B6..." = cererea 0x01); raspunsul vine binar, ca la telefon
    uint8_t bin[sizeof(((BleEvt *)0)->data)];
    size_t n = 0;
    int hi = -1;
    for (char *q = arg; *q && n < sizeof(bin); q++) {
      int v = isxdigit((unsigned char)*q)
                  ? (isdigit((unsigned char)*q) ? *q - '0'
                                                : (toupper(*q) - 'A' + 10))
                  : -1;
      if (v < 0)
        continue; // ignora spatii, '-', ':'
      if (hi < 0)
        hi = v;
      else {
        bin[n++] = (uint8_t)(hi << 4 | v);
        hi = -1;
      }
    }
    if (!n || hi >= 0) {
      tell(conn, "folosire: H <octeti hex>");
      return;
    }
    handleBin(conn, bin, n);
  } else if (c == 'S') {
    status(conn, arg);
  } else if (c == 'P') {
    cmdPos(conn, arg);
  } else if (c == 'M') {
    cmdMap(conn, arg);
  } else if (c == 'X' && conn == CONN_SERIAL) {
    uint16_t id = strtoul(arg, nullptr, 16);
    for (auto &b : blocked)
      if (b == id) {
        b = 0;
        tell(conn, "nu mai ignor %04X", id);
        return;
      }
    for (auto &b : blocked)
      if (!b) {
        b = id;
        tell(conn, "ignor %04X (simulez ca e in afara razei)", id);
        return;
      }
  } else {
    tell(conn,
         "comenzi: L <grup> <nume> <text> | F <grup> <nume> <prieten> | S "
         "[grup] | P %s<lat> <lon> [h_m] | M %s<n>%s",
         conn == CONN_SERIAL ? "" : "<pin> ", conn == CONN_SERIAL ? "" : "<pin> ",
         conn == CONN_SERIAL ? " | X <id>" : "");
  }
}

// ---------------------------------------------------------------------------
// BLE (Nordic UART, conexiuni scurte)
// ---------------------------------------------------------------------------
static void pushBle(uint8_t kind, uint16_t conn, const uint8_t *d = nullptr,
                    size_t n = 0) {
  BleEvt e;
  e.kind = kind;
  e.conn = conn;
  if (n > sizeof(e.data))
    n = sizeof(e.data);
  e.len = n;
  if (n)
    memcpy(e.data, d, n);
  xQueueSend(bleQ, &e, 0);
}

class ServerCB : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *, NimBLEConnInfo &i) override {
    pushBle(EV_CONN, i.getConnHandle());
  }
  void onDisconnect(NimBLEServer *, NimBLEConnInfo &i, int) override {
    pushBle(EV_DISC, i.getConnHandle());
  }
};

class RxCB : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &i) override {
    NimBLEAttValue v = c->getValue();
    pushBle(EV_WRITE, i.getConnHandle(), v.data(), v.length());
  }
};

static void handleBle(BleEvt &e) {
  if (e.kind == EV_CONN) {
    for (auto &c : conns)
      if (!c.used) {
        c = {true, e.conn, millis()};
        break;
      }
    logf("BLE conectat (%d/%d)", server->getConnectedCount(),
         NIMBLE_MAX_CONNECTIONS);
  } else if (e.kind == EV_DISC) {
    for (auto &c : conns)
      if (c.used && c.h == e.conn)
        c.used = false;
    for (auto &p : pend)
      if (p.used && p.conn == e.conn)
        p.used = false;
    logf("BLE deconectat (%d/%d)", server->getConnectedCount(),
         NIMBLE_MAX_CONNECTIONS);
  } else if (e.len) {
    if (e.data[0] >= 0x20) { // text
      char s[sizeof(e.data) + 1];
      memcpy(s, e.data, e.len);
      s[e.len] = 0;
      handleText(e.conn, s);
    } else {
      handleBin(e.conn, e.data, e.len);
    }
  }
}

static uint8_t
currentLoad(uint32_t now) { // cereri pe minut (fereastra glisanta)
  uint32_t el = now - reqBucketMs;
  if (el >= 60000) {
    reqPrev = el >= 120000 ? 0 : reqCur;
    reqCur = 0;
    reqBucketMs = now;
    el = 0;
  }
  uint32_t est = reqCur + (uint32_t)reqPrev * (60000 - el) / 60000;
  return est > 255 ? 255 : est;
}

static uint8_t advLoad = 0;
static void setAdvData() {
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData ad, sr;
  ad.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  ad.addServiceUUID(NimBLEUUID(NUS_SVC));
  // 0xFFFF = company ID rezervat pentru teste
  uint8_t md[6] = {0xFF,
                   0xFF,
                   (uint8_t)(myId & 0xFF),
                   (uint8_t)(myId >> 8),
                   (uint8_t)(int8_t)NimBLEDevice::getPower(),
                   advLoad};
  ad.setManufacturerData(md, sizeof(md));
  sr.setName(myName);
  if (posSet) {
    uint8_t sd[10];
    memcpy(sd, &posLat, 4); // little endian
    memcpy(sd + 4, &posLon, 4);
    sd[8] = posH;
    sd[9] = mapVer;
    sr.setServiceData(NimBLEUUID((uint16_t)POS_UUID16), sd, sizeof(sd));
  }
  adv->setAdvertisementData(ad);
  adv->setScanResponseData(sr);
}

// Reaplica datele de advertising (dupa schimbarea incarcarii sau a pozitiei)
static void refreshAdv() {
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  bool was = adv->isAdvertising();
  if (was)
    adv->stop();
  setAdvData();
  if (was)
    adv->start();
}

static void maintainBle(uint32_t now) {
  for (auto &c : conns)
    if (c.used && now - c.sinceMs >= CONN_MAX_MS) {
      logf("conexiune BLE prea lunga, o inchid");
      server->disconnect(c.h);
      c.sinceMs = now; // nu repetam pana vine EV_DISC
    }
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  uint8_t load = currentLoad(now);
  if (load != advLoad) {
    advLoad = load;
    refreshAdv();
  }
  if (!adv->isAdvertising() &&
      server->getConnectedCount() < NIMBLE_MAX_CONNECTIONS)
    adv->start();
}

// ---------------------------------------------------------------------------
// Sarcini periodice
// ---------------------------------------------------------------------------
static void periodic() {
  uint32_t now = millis();

  static uint32_t nextHello = 0;
  if ((int32_t)(now - nextHello) >= 0) {
    sendHello();
    nextHello = now + HELLO_MS - HELLO_JITTER_MS + random(2 * HELLO_JITTER_MS);
  }

  static uint32_t lastLinks = 0;
  if (now - lastLinks >= 500) {
    lastLinks = now;
    updateLinks(now);
  }

  uint32_t sinceLsa = now - lastLsaMs;
  if ((lsaUrgent && sinceLsa >= LSA_MIN_GAP_MS) ||
      (lsaSoft && sinceLsa >= LSA_SOFT_GAP_MS) || sinceLsa >= LSA_REFRESH_MS)
    originateLsa();

  static uint32_t lastSync = 0;
  if (now - lastSync >= 50) {
    lastSync = now;
    syncStep();
  }

  static uint32_t lastRoute = 0;
  if (topoDirty && now - lastRoute >= 100) {
    lastRoute = now;
    computeRoutes();
  }

  static uint32_t lastSec = 0;
  if (now - lastSec < 1000)
    return;
  lastSec = now;

  for (auto &l : db)
    if (l.used && l.origin != myId && now - l.rxMs >= LSA_MAX_AGE_MS) {
      logf("LSA %04X expirat", l.origin);
      l.used = false;
      topoDirty = true;
    }
  for (auto &e : entries)
    if (e.used && now - e.ts >= ENTRY_TTL_MS && !focusActive(&e, now))
      e.used = false;
  for (auto &p : pend)
    if (p.used && (int32_t)(now - p.deadline) >= 0) {
      p.used = false;
      sendErr(p.conn, p.text, 2);
    }
  maintainBle(now);
}

static void readSerial() {
  static char line[200];
  static size_t n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (n) {
        line[n] = 0;
        n = 0;
        handleText(CONN_SERIAL, line);
      }
    } else if (n < sizeof(line) - 1) {
      line[n++] = c;
    }
  }
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(200);
  pinMode(LED_PIN, OUTPUT);
  ledWrite(false);
  nowQ = xQueueCreate(32, sizeof(NowItem));
  bleQ = xQueueCreate(16, sizeof(BleEvt));

  Preferences pr;
  pr.begin("festmesh", false);
  bootCount = pr.getUInt("boot", 0) + 1;
  pr.putUInt("boot", bootCount);
  posSet = pr.getBool("pos", false);
  posLat = pr.getInt("lat", 0);
  posLon = pr.getInt("lon", 0);
  posH = pr.getUChar("h", 0);
  mapVer = pr.getUChar("mapv", 0);
  pr.end();

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
  esp_wifi_get_mac(WIFI_IF_STA, myMac);
#ifdef NODE_ID
  myId = NODE_ID;
#else
  myId = (myMac[4] << 8) | myMac[5];
#endif
  snprintf(myName, sizeof(myName), "FestGW-%04X", myId);
  randomSeed(esp_random());

  if (esp_now_init() != ESP_OK)
    ESP.restart();
  esp_now_register_recv_cb(onNowRecv);
  addPeer(BCAST);

  NimBLEDevice::init(myName);
  NimBLEDevice::setPower(BLE_TX_DBM);
  NimBLEDevice::setMTU(247);
  server = NimBLEDevice::createServer();
  server->setCallbacks(new ServerCB());
  server->advertiseOnDisconnect(true);
  NimBLEService *svc = server->createService(NUS_SVC);
  svc->createCharacteristic(NUS_RX,
                            NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR)
      ->setCallbacks(new RxCB());
  txChar = svc->createCharacteristic(NUS_TX, NIMBLE_PROPERTY::NOTIFY);
  server->start();
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->setMinInterval(ADV_ITVL_UNITS);
  adv->setMaxInterval(ADV_ITVL_UNITS);
  setAdvData();
  adv->start();

  originateLsa();
  computeRoutes();
  Serial.printf("\n=== %s  MAC %02X:%02X:%02X:%02X:%02X:%02X  boot #%lu ===\n",
                myName, myMac[0], myMac[1], myMac[2], myMac[3], myMac[4],
                myMac[5], (unsigned long)bootCount);
  if (posSet)
    Serial.printf("pozitie: %.7f %.7f, h %.1f m, harta v%u\n", posLat / 1e7,
                  posLon / 1e7, posH / 10.0f, mapVer);
  else
    Serial.println("pozitie: NESETATA -> P <lat> <lon> [h_m]");
  Serial.println("comenzi: L <grup> <nume> <text> | F <grup> <nume> <prieten> "
                 "| S [grup] | P <lat> <lon> [h_m] | M <n> | X <id>");
}

void loop() {
  NowItem it;
  while (xQueueReceive(nowQ, &it, 0) == pdTRUE) {
    if (isBlocked(it.mac))
      continue;
    switch (it.buf[1]) {
    case T_HELLO:
      onHello(it);
      break;
    case T_LSA:
      onLsa(it);
      break;
    case T_DATA:
      onData(it);
      break;
    }
  }
  BleEvt e;
  while (xQueueReceive(bleQ, &e, 0) == pdTRUE)
    handleBle(e);
  readSerial();
  periodic();
  if (ledOn && (int32_t)(millis() - ledOffAt) >= 0)
    ledWrite(false);
  delay(1);
}
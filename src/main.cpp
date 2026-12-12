// TEST gateway: BLE (NimBLE) + ESP-NOW, cu "case" de grup alese prin consistent
// hashing.
//
// Telefon --BLE--> GW origine --ESP-NOW--> CASA grupului --ESP-NOW--> GW-urile
// membrilor --BLE--> Telefon
//
// - Toate gateway-urile anunta acelasi serviciu BLE; numele arata incarcarea:
// "FMF-GW1 1/2".
//   Cand e plin, gateway-ul nu mai face advertising (refuza telefoane noi).
// - Inelul: fiecare gateway activ are pozitia fnv32(MAC). Casele unui grup sunt
// primele
//   HOME_REPLICAS gateway-uri ACTIVE de pe inel, pornind de la fnv32(id_grup).
//   REG merge la toate casele (replici), POS merge la casa primara. Daca
//   primara cade, urmatoarea devine primara si are deja inregistrarile ->
//   failover imediat.
// - Stare "soft": inregistrarile se reimprospateaza la REG_REFRESH_MS si expira
// dupa REG_TTL_MS.
//
// Comenzi text din nRF Connect (caracteristica CMD, Text/UTF-8):
//   J <grup> <nume>   intra in grup        ex: J prieteni andrei
//   P <text>          trimite "pozitia"    ex: P 44.4268,26.1025
//   S                 stare (gateway, case, RSSI)
//   L                 iese din grup
// Raspunsurile si mesajele prietenilor vin ca notificari pe caracteristica EVT.

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <stdarg.h>
#include <stddef.h>


#if __has_include(<esp_arduino_version.h>)
#include <esp_arduino_version.h>
#endif
#ifndef ESP_ARDUINO_VERSION_MAJOR
#define ESP_ARDUINO_VERSION_MAJOR 2
#endif

#ifndef GW_NAME
#define GW_NAME "FMF-GW"
#endif
#ifndef NET_ID
#define NET_ID 0x44
#endif
#ifndef WIFI_CHANNEL
#define WIFI_CHANNEL 1
#endif
#ifndef MAX_PHONES
#define MAX_PHONES 2
#endif

// Nordic UART Service (NUS) - recunoscut automat de "Serial Bluetooth Terminal"
#define SVC_UUID "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
#define CMD_UUID                                                               \
  "6E400002-B5A3-F393-E0A9-E50E24DCCA9E" // telefon -> GW (write, text)
#define EVT_UUID                                                               \
  "6E400003-B5A3-F393-E0A9-E50E24DCCA9E" // GW -> telefon (notify, text)

static const int HOME_REPLICAS = 2;
static const uint32_t HELLO_MS = 500;
static const uint32_t GW_TIMEOUT_MS = 2000;
static const uint32_t REG_REFRESH_MS = 5000;
static const uint32_t REG_TTL_MS = 15000;
static const int RSSI_WEAK =
    -70; // sub asta: semnal slab, telefonul ar trebui sa caute alt GW
static const int RSSI_OK = -65; // histerezis: revine la "bun" abia peste -65

// ---------------------------------------------------------------------------
// Pachet ESP-NOW
// ---------------------------------------------------------------------------
enum PktType : uint8_t { PT_HELLO = 1, PT_REG, PT_UNREG, PT_POS, PT_FWD };
static const char *typeName(uint8_t t) {
  switch (t) {
  case PT_HELLO:
    return "HELLO";
  case PT_REG:
    return "REG";
  case PT_UNREG:
    return "UNREG";
  case PT_POS:
    return "POS";
  case PT_FWD:
    return "FWD";
  }
  return "?";
}

static const size_t MAX_TEXT = 160;
static const size_t NAME_LEN = 16;

#pragma pack(push, 1)
struct Packet {
  uint16_t magic;
  uint8_t type;
  uint32_t seq;
  uint64_t gid;          // id grup (REG/UNREG/POS/FWD)
  char member[NAME_LEN]; // nume membru; la HELLO = numele gateway-ului
  uint8_t origin[6];     // GW-ul unde e conectat telefonul expeditor (POS/FWD)
  uint8_t load, maxp;    // HELLO: incarcare
  uint8_t tlen;
  char text[MAX_TEXT];
};
#pragma pack(pop)
static const size_t PKT_HDR = offsetof(Packet, text);
static const uint16_t PKT_MAGIC = 0xE700 | (NET_ID & 0xFF);
static_assert(sizeof(Packet) <= ESP_NOW_MAX_DATA_LEN, "pachet prea mare");

struct NowItem {
  uint8_t mac[6];
  uint8_t len;
  uint8_t buf[ESP_NOW_MAX_DATA_LEN];
};

// Evenimente BLE (din task-ul NimBLE -> loop)
enum BleKind : uint8_t { EV_CONN, EV_DISC, EV_WRITE };
struct BleEvt {
  uint8_t kind;
  uint16_t conn;
  char addr[18];
  uint8_t len;
  char data[MAX_TEXT + 1];
};

// ---------------------------------------------------------------------------
// Stare
// ---------------------------------------------------------------------------
static QueueHandle_t nowQ, bleQ;
static uint8_t ownMac[6];
static const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static uint32_t txSeq = 0;

struct Gw {
  bool used, up;
  uint8_t mac[6];
  char name[NAME_LEN];
  uint8_t load, maxp;
  uint32_t lastMs;
};
static const int MAX_GW = 16;
static Gw gws[MAX_GW];

struct Phone {
  bool used, joined, weak;
  uint16_t conn;
  char addr[18];
  char group[NAME_LEN];
  char member[NAME_LEN];
  uint64_t gid;
};
static Phone phones[MAX_PHONES + 2];

struct Reg { // tinut de case
  bool used;
  uint64_t gid;
  char member[NAME_LEN];
  uint8_t gw[6];
  uint32_t lastMs;
};
static const int MAX_REG = 64;
static Reg regs[MAX_REG];

static NimBLEServer *server;
static NimBLECharacteristic *evtChar;
static bool advDirty = true;
static bool ringChanged = false;

// LED
#define LED_PIN 2
static uint32_t ledOffAt = 0;
static bool ledOn = false;
static void blink(uint32_t ms) {
  uint32_t off = millis() + ms;
  if (ledOn && (int32_t)(ledOffAt - off) > 0)
    return;
  digitalWrite(LED_PIN, HIGH);
  ledOn = true;
  ledOffAt = off;
}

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
static uint64_t fnv64(const char *s) {
  uint64_t h = 1469598103934665603ull;
  for (; *s; s++)
    h = (h ^ (uint8_t)*s) * 1099511628211ull;
  return h;
}

static void copyName(char *dst, const char *src) {
  strncpy(dst, src, NAME_LEN - 1);
  dst[NAME_LEN - 1] = 0;
}

static bool isSelf(const uint8_t *m) { return memcmp(m, ownMac, 6) == 0; }

static Gw *findGw(const uint8_t *mac) {
  for (auto &g : gws)
    if (g.used && memcmp(g.mac, mac, 6) == 0)
      return &g;
  return nullptr;
}

static const char *gwName(const uint8_t *mac) {
  if (isSelf(mac))
    return GW_NAME;
  Gw *g = findGw(mac);
  return g ? g->name : "GW?";
}

static int phoneCount() {
  int n = 0;
  for (auto &p : phones)
    n += p.used;
  return n;
}

static Phone *phoneByConn(uint16_t c) {
  for (auto &p : phones)
    if (p.used && p.conn == c)
      return &p;
  return nullptr;
}

// Notificare text catre un telefon
static void tell(uint16_t conn, const char *fmt, ...) {
  char m[MAX_TEXT + 40];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(m, sizeof(m), fmt, ap);
  va_end(ap);
  if (n < 0)
    return;
  if (n > (int)sizeof(m) - 1)
    n = sizeof(m) - 1;
  evtChar->notify((const uint8_t *)m, n, conn);
}

// ---------------------------------------------------------------------------
// Inelul (consistent hashing)
// ---------------------------------------------------------------------------
struct RingNode {
  uint32_t h;
  const uint8_t *mac;
};

static int buildRing(RingNode *r) {
  int n = 0;
  r[n++] = {fnv32(ownMac, 6), ownMac};
  for (auto &g : gws)
    if (g.used && g.up)
      r[n++] = {fnv32(g.mac, 6), g.mac};
  // sortare simpla (n <= 17)
  for (int i = 1; i < n; i++)
    for (int j = i; j > 0 && r[j].h < r[j - 1].h; j--) {
      RingNode t = r[j];
      r[j] = r[j - 1];
      r[j - 1] = t;
    }
  return n;
}

// Casele grupului: primele HOME_REPLICAS noduri active de la fnv32(gid) in
// sensul acelor de ceas
static int homesFor(uint64_t gid, const uint8_t **out) {
  RingNode r[MAX_GW + 1];
  int n = buildRing(r);
  uint32_t gh = fnv32(&gid, sizeof(gid));
  int start = 0;
  while (start < n && r[start].h < gh)
    start++;
  if (start == n)
    start = 0;
  int k = n < HOME_REPLICAS ? n : HOME_REPLICAS;
  for (int i = 0; i < k; i++)
    out[i] = r[(start + i) % n].mac;
  return k;
}

static String homesStr(uint64_t gid) {
  const uint8_t *h[HOME_REPLICAS];
  int k = homesFor(gid, h);
  String s;
  for (int i = 0; i < k; i++) {
    if (i)
      s += ", ";
    s += gwName(h[i]);
    if (i == 0)
      s += "(primara)";
  }
  return s;
}

// ---------------------------------------------------------------------------
// ESP-NOW
// ---------------------------------------------------------------------------
static void enqueueNow(const uint8_t *mac, const uint8_t *data, int len) {
  if (len <= 0 || len > ESP_NOW_MAX_DATA_LEN)
    return;
  NowItem it;
  memcpy(it.mac, mac, 6);
  it.len = len;
  memcpy(it.buf, data, len);
  xQueueSend(nowQ, &it, 0);
}
#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onNowRecv(const esp_now_recv_info_t *info, const uint8_t *d,
                      int len) {
  enqueueNow(info->src_addr, d, len);
}
#else
static void onNowRecv(const uint8_t *mac, const uint8_t *d, int len) {
  enqueueNow(mac, d, len);
}
#endif

static void ensurePeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac))
    return;
  esp_now_peer_info_t p = {};
  memcpy(p.peer_addr, mac, 6);
  p.channel = WIFI_CHANNEL;
  p.ifidx = WIFI_IF_STA;
  esp_now_add_peer(&p);
}

static void handlePacket(const uint8_t *from, const Packet &p);

// Trimite unui gateway (sau proceseaza local daca e chiar acest gateway)
static void sendTo(const uint8_t *mac, Packet &p) {
  p.magic = PKT_MAGIC;
  p.seq = ++txSeq;
  if (isSelf(mac)) {
    handlePacket(ownMac, p);
    return;
  }
  ensurePeer(mac);
  esp_err_t e = ESP_FAIL;
  for (int i = 0; i < 5; i++) {
    e = esp_now_send(mac, (const uint8_t *)&p, PKT_HDR + p.tlen);
    if (e != ESP_ERR_ESPNOW_NO_MEM)
      break;
    delay(2);
  }
  if (e != ESP_OK)
    logf("send %s -> %s eroare %s", typeName(p.type), gwName(mac),
         esp_err_to_name(e));
}

static void newPacket(Packet &p, uint8_t type) {
  memset(&p, 0, PKT_HDR);
  p.type = type;
}

// Inregistreaza un telefon la toate casele grupului lui
static void registerPhone(const Phone &ph, uint8_t type = PT_REG) {
  const uint8_t *h[HOME_REPLICAS];
  int k = homesFor(ph.gid, h);
  Packet p;
  newPacket(p, type);
  p.gid = ph.gid;
  copyName(p.member, ph.member);
  for (int i = 0; i < k; i++)
    sendTo(h[i], p);
}

// ---------------------------------------------------------------------------
// Registrul (rolul de casa)
// ---------------------------------------------------------------------------
static void regUpsert(uint64_t gid, const char *member, const uint8_t *gw) {
  Reg *slot = nullptr;
  for (auto &r : regs) {
    if (r.used && r.gid == gid && strncmp(r.member, member, NAME_LEN) == 0) {
      slot = &r;
      break;
    }
    if (!r.used && !slot)
      slot = &r;
  }
  if (!slot) {
    logf("registru plin");
    return;
  }
  bool isNew = !slot->used || memcmp(slot->gw, gw, 6) != 0;
  slot->used = true;
  slot->gid = gid;
  copyName(slot->member, member);
  memcpy(slot->gw, gw, 6);
  slot->lastMs = millis();
  if (isNew)
    logf("CASA: %s e acum la %s", slot->member, gwName(gw));
}

static void regRemove(uint64_t gid, const char *member, const uint8_t *gw) {
  for (auto &r : regs)
    if (r.used && r.gid == gid && strncmp(r.member, member, NAME_LEN) == 0 &&
        memcmp(r.gw, gw, 6) == 0) {
      r.used = false;
      logf("CASA: %s a iesit (%s)", member, gwName(gw));
    }
}

// ---------------------------------------------------------------------------
// Procesare pachete
// ---------------------------------------------------------------------------
static void handlePacket(const uint8_t *from, const Packet &p) {
  switch (p.type) {
  case PT_HELLO: {
    Gw *g = findGw(from);
    if (!g) {
      for (auto &x : gws)
        if (!x.used) {
          g = &x;
          memset(g, 0, sizeof(*g));
          g->used = true;
          memcpy(g->mac, from, 6);
          break;
        }
      if (!g)
        return;
      ensurePeer(from);
    }
    copyName(g->name, p.member);
    g->load = p.load;
    g->maxp = p.maxp;
    g->lastMs = millis();
    if (!g->up) {
      g->up = true;
      ringChanged = true;
      logf("gateway UP: %s", g->name);
    }
    blink(10);
    break;
  }
  case PT_REG:
    regUpsert(p.gid, p.member, from);
    break;
  case PT_UNREG:
    regRemove(p.gid, p.member, from);
    break;
  case PT_POS: {
    // Sunt casa: trimit FWD la fiecare gateway (distinct) care are membri in
    // grup
    const uint8_t *sent[MAX_REG];
    int ns = 0;
    for (auto &r : regs) {
      if (!r.used || r.gid != p.gid)
        continue;
      if (memcmp(r.gw, p.origin, 6) == 0)
        continue; // originea livreaza local
      bool dup = false;
      for (int i = 0; i < ns; i++)
        dup |= memcmp(sent[i], r.gw, 6) == 0;
      if (dup)
        continue;
      sent[ns++] = r.gw;
      Packet f = p;
      f.type = PT_FWD;
      sendTo(r.gw, f);
    }
    logf("CASA: POS de la %s@%s -> %d gateway-uri", p.member, gwName(p.origin),
         ns);
    break;
  }
  case PT_FWD: {
    int n = 0;
    for (auto &ph : phones) {
      if (!ph.used || !ph.joined || ph.gid != p.gid)
        continue;
      if (strncmp(ph.member, p.member, NAME_LEN) == 0)
        continue;
      tell(ph.conn, "%s@%s: %.*s", p.member, gwName(p.origin), p.tlen, p.text);
      n++;
    }
    blink(150);
    logf("FWD %s@%s -> %d telefoane: %.*s", p.member, gwName(p.origin), n,
         p.tlen, p.text);
    break;
  }
  }
}

static void handleNow(const NowItem &it) {
  if (it.len < PKT_HDR || isSelf(it.mac))
    return;
  Packet p;
  memcpy(&p, it.buf, it.len);
  if (p.magic != PKT_MAGIC || p.tlen > MAX_TEXT || PKT_HDR + p.tlen != it.len)
    return;
  handlePacket(it.mac, p);
}

// ---------------------------------------------------------------------------
// Comenzi de la telefon
// ---------------------------------------------------------------------------
static void cmdStatus(Phone &ph) {
  int8_t rssi = 0;
  ble_gap_conn_rssi(ph.conn, &rssi);
  tell(ph.conn, "[%s] tel %d/%d, rssi tau %d dBm%s", GW_NAME, phoneCount(),
       MAX_PHONES, rssi, rssi < RSSI_WEAK ? " (SLAB)" : "");
  String g = "[" GW_NAME "] gateway-uri active:";
  for (auto &x : gws)
    if (x.used && x.up)
      g += " " + String(x.name) + "(" + x.load + "/" + x.maxp + ")";
  tell(ph.conn, "%s", g.c_str());
  if (ph.joined)
    tell(ph.conn, "[%s] grup %s ca %s, case: %s", GW_NAME, ph.group, ph.member,
         homesStr(ph.gid).c_str());
  else
    tell(ph.conn, "[%s] nu esti in niciun grup: J <grup> <nume>", GW_NAME);
}

static void handleCmd(Phone &ph, char *s) {
  while (*s == ' ')
    s++;
  // scoatem \r\n de la final
  for (int i = strlen(s) - 1;
       i >= 0 && (s[i] == '\r' || s[i] == '\n' || s[i] == ' '); i--)
    s[i] = 0;
  char c = toupper(s[0]);
  char *arg = s[0] ? s + 1 : s;
  while (*arg == ' ')
    arg++;

  if (c == 'J') {
    char grp[NAME_LEN] = {0}, mem[NAME_LEN] = {0};
    if (sscanf(arg, "%15s %15s", grp, mem) != 2) {
      tell(ph.conn, "[%s] folosire: J <grup> <nume>", GW_NAME);
      return;
    }
    if (ph.joined)
      registerPhone(ph, PT_UNREG);
    copyName(ph.group, grp);
    copyName(ph.member, mem);
    ph.gid = fnv64(grp);
    ph.joined = true;
    registerPhone(ph);
    tell(ph.conn, "[%s] %s in grupul %s, case: %s", GW_NAME, mem, grp,
         homesStr(ph.gid).c_str());
    logf("JOIN %s in %s (%s), case: %s", mem, grp, ph.addr,
         homesStr(ph.gid).c_str());
  } else if (c == 'P') {
    if (!ph.joined) {
      tell(ph.conn, "[%s] intai J <grup> <nume>", GW_NAME);
      return;
    }
    size_t n = strlen(arg);
    if (n > MAX_TEXT)
      n = MAX_TEXT;
    // 1) livrare locala: alti membri ai grupului pe acest gateway
    for (auto &o : phones)
      if (o.used && o.joined && &o != &ph && o.gid == ph.gid)
        tell(o.conn, "%s@%s: %.*s", ph.member, GW_NAME, (int)n, arg);
    // 2) la casa primara
    const uint8_t *h[HOME_REPLICAS];
    homesFor(ph.gid, h);
    Packet p;
    newPacket(p, PT_POS);
    p.gid = ph.gid;
    copyName(p.member, ph.member);
    memcpy(p.origin, ownMac, 6);
    p.tlen = n;
    memcpy(p.text, arg, n);
    sendTo(h[0], p);
    tell(ph.conn, "[%s] trimis prin casa %s", GW_NAME, gwName(h[0]));
    logf("POS %s -> casa %s: %.*s", ph.member, gwName(h[0]), (int)n, arg);
  } else if (c == 'S') {
    cmdStatus(ph);
  } else if (c == 'L') {
    if (ph.joined)
      registerPhone(ph, PT_UNREG);
    ph.joined = false;
    tell(ph.conn, "[%s] ai iesit din grup", GW_NAME);
  } else {
    tell(ph.conn, "[%s] comenzi: J <grup> <nume> | P <text> | S | L", GW_NAME);
  }
}

// ---------------------------------------------------------------------------
// BLE
// ---------------------------------------------------------------------------
static void pushBle(uint8_t kind, uint16_t conn, const std::string &addr,
                    const uint8_t *d = nullptr, size_t n = 0) {
  BleEvt e = {};
  e.kind = kind;
  e.conn = conn;
  strncpy(e.addr, addr.c_str(), sizeof(e.addr) - 1);
  if (n > MAX_TEXT)
    n = MAX_TEXT;
  e.len = n;
  if (n)
    memcpy(e.data, d, n);
  e.data[n] = 0;
  xQueueSend(bleQ, &e, 0);
}

class ServerCB : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *, NimBLEConnInfo &i) override {
    pushBle(EV_CONN, i.getConnHandle(), i.getAddress().toString());
  }
  void onDisconnect(NimBLEServer *, NimBLEConnInfo &i, int) override {
    pushBle(EV_DISC, i.getConnHandle(), i.getAddress().toString());
  }
};

class CmdCB : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &i) override {
    NimBLEAttValue v = c->getValue();
    pushBle(EV_WRITE, i.getConnHandle(), i.getAddress().toString(), v.data(),
            v.length());
  }
};

static void updateAdvertising() {
  advDirty = false;
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->stop();
  int n = phoneCount();
  if (n >= MAX_PHONES) {
    logf("PLIN (%d/%d): nu mai fac advertising", n, MAX_PHONES);
    return;
  }
  char name[28];
  snprintf(name, sizeof(name), "%s %d/%d", GW_NAME, n, MAX_PHONES);
  NimBLEAdvertisementData ad, sr;
  ad.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  ad.addServiceUUID(NimBLEUUID(SVC_UUID));
  sr.setName(name);
  adv->setAdvertisementData(ad);
  adv->setScanResponseData(sr);
  adv->start();
}

static void handleBle(BleEvt &e) {
  if (e.kind == EV_CONN) {
    Phone *ph = nullptr;
    for (auto &p : phones)
      if (!p.used) {
        ph = &p;
        break;
      }
    if (!ph) {
      server->disconnect(e.conn);
      return;
    }
    memset(ph, 0, sizeof(*ph));
    ph->used = true;
    ph->conn = e.conn;
    strncpy(ph->addr, e.addr, sizeof(ph->addr) - 1);
    logf("BLE conectat %s (%d/%d)", e.addr, phoneCount(), MAX_PHONES);
    advDirty = true;
  } else if (e.kind == EV_DISC) {
    Phone *ph = phoneByConn(e.conn);
    if (ph) {
      if (ph->joined)
        registerPhone(*ph, PT_UNREG);
      ph->used = false;
    }
    logf("BLE deconectat %s (%d/%d)", e.addr, phoneCount(), MAX_PHONES);
    advDirty = true;
  } else {
    Phone *ph = phoneByConn(e.conn);
    if (ph)
      handleCmd(*ph, e.data);
  }
}

// ---------------------------------------------------------------------------
// Sarcini periodice
// ---------------------------------------------------------------------------
static void periodic() {
  uint32_t now = millis();

  static uint32_t lastHello = 0;
  if (now - lastHello >= HELLO_MS) {
    lastHello = now;
    Packet p;
    newPacket(p, PT_HELLO);
    p.magic = PKT_MAGIC;
    p.seq = ++txSeq;
    copyName(p.member, GW_NAME);
    p.load = phoneCount();
    p.maxp = MAX_PHONES;
    esp_now_send(BCAST, (const uint8_t *)&p, PKT_HDR);
  }

  for (auto &g : gws)
    if (g.used && g.up && (int32_t)(now - g.lastMs) >= (int32_t)GW_TIMEOUT_MS) {
      g.up = false;
      ringChanged = true;
      logf("gateway DOWN: %s", g.name);
      for (auto &ph : phones)
        if (ph.used)
          tell(ph.conn, "[%s] %s a cazut", GW_NAME, g.name);
    }

  // Reinregistrare: imediat cand se schimba inelul, altfel periodic
  static uint32_t lastRefresh = 0;
  if (ringChanged || now - lastRefresh >= REG_REFRESH_MS) {
    if (ringChanged) {
      for (auto &ph : phones)
        if (ph.used && ph.joined)
          tell(ph.conn, "[%s] inel schimbat, case noi: %s", GW_NAME,
               homesStr(ph.gid).c_str());
    }
    ringChanged = false;
    lastRefresh = now;
    for (auto &ph : phones)
      if (ph.used && ph.joined)
        registerPhone(ph);
  }

  // millis() proaspat: registerPhone() de mai sus poate seta lastMs > now
  // (inregistrare locala), iar now - lastMs ar da underflow -> expirare falsa
  now = millis();
  for (auto &r : regs)
    if (r.used && (int32_t)(now - r.lastMs) >= (int32_t)REG_TTL_MS) {
      r.used = false;
      logf("CASA: %s expirat", r.member);
    }

  // RSSI: avertizare cand telefonul scade sub prag (cu histerezis)
  static uint32_t lastRssi = 0;
  if (now - lastRssi >= 2000) {
    lastRssi = now;
    for (auto &ph : phones) {
      if (!ph.used)
        continue;
      int8_t rssi = 0;
      if (ble_gap_conn_rssi(ph.conn, &rssi) != 0)
        continue;
      if (!ph.weak && rssi < RSSI_WEAK) {
        ph.weak = true;
        tell(ph.conn, "[%s] semnal SLAB %d dBm: cauta alt gateway", GW_NAME,
             rssi);
        logf("%s rssi %d SLAB", ph.addr, rssi);
      } else if (ph.weak && rssi > RSSI_OK) {
        ph.weak = false;
        tell(ph.conn, "[%s] semnal bun din nou %d dBm", GW_NAME, rssi);
      }
    }
  }
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(200);
  pinMode(LED_PIN, OUTPUT);
  nowQ = xQueueCreate(32, sizeof(NowItem));
  bleQ = xQueueCreate(16, sizeof(BleEvt));

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
  esp_wifi_get_mac(WIFI_IF_STA, ownMac);
  if (esp_now_init() != ESP_OK)
    ESP.restart();
  esp_now_register_recv_cb(onNowRecv);
  ensurePeer(BCAST);

  NimBLEDevice::init(GW_NAME);
  NimBLEDevice::setMTU(247);
  server = NimBLEDevice::createServer();
  server->setCallbacks(new ServerCB());
  server->advertiseOnDisconnect(
      false); // advertising-ul il controlam noi (incarcare)
  NimBLEService *svc = server->createService(SVC_UUID);
  svc->createCharacteristic(CMD_UUID,
                            NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR)
      ->setCallbacks(new CmdCB());
  evtChar = svc->createCharacteristic(EVT_UUID, NIMBLE_PROPERTY::NOTIFY);
  server->start();

  Serial.printf(
      "\n=== %s  MAC %02X:%02X:%02X:%02X:%02X:%02X  pozitie inel %08lX ===\n",
      GW_NAME, ownMac[0], ownMac[1], ownMac[2], ownMac[3], ownMac[4], ownMac[5],
      (unsigned long)fnv32(ownMac, 6));
}

void loop() {
  NowItem it;
  while (xQueueReceive(nowQ, &it, 0) == pdTRUE)
    handleNow(it);
  BleEvt e;
  while (xQueueReceive(bleQ, &e, 0) == pdTRUE)
    handleBle(e);
  if (advDirty)
    updateAdvertising();
  periodic();
  if (ledOn && (int32_t)(millis() - ledOffAt) >= 0) {
    digitalWrite(LED_PIN, LOW);
    ledOn = false;
  }
  delay(1);
}
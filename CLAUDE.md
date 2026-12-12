# FestMesh – rețeaua dintre gateway-uri

Context pentru Claude: sistem de localizare a prietenilor la festivaluri, fără semnal mobil și fără internet.
Acest fișier descrie deciziile luate pentru **rețeaua dintre gateway-uri** și motivele lor.
Respectă deciziile de mai jos; dacă propui altceva, spune explicit ce schimbi și de ce.

> **Actualizare 10.12.2026.** Secțiunile marcate **(NOU)** au fost adăugate după testele cu aplicația
> Android de test și după discuțiile despre rază și relee. Cele marcate **PROPUNERE** nu sunt încă
> decizii: trebuie confirmate de echipă (Rareș + Alex) înainte de implementare.
> Secțiunea „Starea actuală a firmware-ului” a fost rescrisă după codul urcat pe plăci la această dată.
>
> **Actualizare 11.12.2026.** Adăugată secțiunea **„Platforma iOS – OPȚIONAL”**: se face doar după ce
> aplicația Android e gata și demo-ul (11.12, 20:00–22:00) a trecut. Nu blochează nimic din partea Android.

## Arhitectura pe scurt

```
telefon ──BLE──> gateway ──ESP-NOW──> ... ──ESP-NOW──> gateway ──BLE──> telefon
```

- **Telefoanele NU sunt noduri de rețea.** Nu există P2P între telefoane. Fiecare telefon se conectează
  independent, prin BLE, la un gateway. (Diferența față de Meshtastic/Bridgefy.)
  *Excepție propusă: semnal BLE pasiv + detecție colaborativă – vezi secțiunea „Relee” mai jos.*
- **Gateway-urile sunt fixe, suspendate** deasupra mulțimii (vizibilitate directă între ele, topologie stabilă).
- Între gateway-uri e un **mesh de infrastructură** (partial mesh, multi-hop): fiecare gateway vede direct
  câțiva vecini și ajunge la restul prin ei.
- Totul e local: ESP-NOW folosește radioul Wi-Fi direct, MAC la MAC, fără router, IP sau internet.
- Modelul de business e B2B: organizatorul festivalului instalează gateway-urile și integrează funcția
  în aplicația lui. Argumentul principal pentru organizator e **siguranța** (densitatea mulțimii, staff, persoane pierdute).

## Hardware și platformă

- Prototip: ESP32 (~30 lei/buc.). În producție se poate trece pe hardware mai performant fără să se schimbe conceptul.
- ESP32-S2 nu are Bluetooth – nu se folosește.
- PlatformIO cu Arduino core 3.x (fixat în `platformio.ini`: `platformio/espressif32@8.0.0`, care are deja
  core 3.x; pioarduino merge și el), bibliotecă **NimBLE-Arduino 2.x**. Un singur mediu, `festgw`.
- BLE și Wi-Fi împart antena pe ESP32: ESP-NOW poate pierde pachete când BLE e activ. Acceptabil,
  pentru că locațiile se retrimit periodic.

## Legătura dintre gateway-uri: ESP-NOW

ESP-NOW este **doar stratul de legătură**: trimite un cadru către un vecin din rază. Nu are rutare.
Rutarea se implementează în firmware, peste ESP-NOW (analogie: ESP-NOW = cablul Ethernet, OSPF rulează deasupra).

Constrângeri de respectat:
- toate gateway-urile pe **același canal Wi-Fi** (`ESPNOW_CHANNEL`, implicit 1);
- max **250 B** pe cadru;
- max **20 de peeri unicast** per nod (suficient pentru 3–8 vecini);
- **broadcast nu are ACK/retransmitere; unicast are** → datele merg unicast, hop cu hop.

## Protocolul de rutare: link-state, OLSR simplificat (DECIS)

Nu există un protocol standard gata făcut peste ESP-NOW (bibliotecile existente fac flooding sau arbori;
ESP-WIFI-MESH și painlessMesh nu folosesc ESP-NOW). Se scrie un protocol propriu, inspirat din OLSR.

Fiecare gateway cunoaște **toată topologia** și are drum spre **oricare alt gateway** (ca în OSPF).
Funcționează bine pentru că gateway-urile sunt fixe, deci topologia se schimbă rar.

Trei tipuri de mesaje:

1. **HELLO** – broadcast la 2–3 s, doar către vecinii direcți, fără retransmitere.
   Conține: ID-ul nodului + vecinii pe care îi aude și calitatea legăturii.
   Vecin fără HELLO ~10 s → legătură considerată moartă.
2. **LSA** (Link State Advertisement) – flooding în toată rețeaua, cu număr de secvență + deduplicare.
   Conține: ID, versiune, lista vecinilor cu costul fiecărei legături.
   Se trimite la schimbare + reîmprospătare la câteva minute.
   Fiecare nod rulează **Dijkstra** pe harta adunată → tabelă de rutare (destinație → next hop).
3. **DATA** – **unicast** hop cu hop: sursă, destinație, TTL, payload criptat.

Metrica legăturii: **ETX** (Expected Transmission Count), calculat din rata de HELLO-uri primite
față de cele așteptate. Mai fiabil decât RSSI singur.

Avantaj important: link-state dă fiecărui nod **lista completă a gateway-urilor active** – exact ce
îi trebuie consistent hashing-ului.

Atenție la cele două planuri:
- **plan de control** (HELLO, LSA): LSA-urile merg prin flooding – e necesar, fiindcă din ele se construiește
  tabela de rutare, și e ieftin, fiindcă sunt rare (doar la schimbare + reîmprospătare la minute);
- **plan de date** (locațiile): NICIODATĂ flooding, doar unicast pe tabela de rutare, direct spre casa grupului.

Variante respinse:
- **Flooding pentru date**: OK pentru demo pe 2–5 plăci, NU scalează
  (fiecare pachet retransmis de toate cele ~200 de noduri).
- **OLSR clasic pur (RFC 3626)**: TC periodic la 5 s și MPR sunt gândite pentru noduri mobile; alege drumul
  după hop-uri, nu după ETX. Alternativă discutată, nedecisă: OLSR clasic cu MPR + extensia ETX (ca olsrd),
  sau OLSRv2 (RFC 7181), dacă se vrea conformitate cu standardul și potrivire 1:1 cu simularea ns-3.
- **B.A.T.M.A.N. / distance-vector**: nu dă lista completă de gateway-uri.
- **Arbore spre o rădăcină centrală (tip RPL) + registru central**: rădăcina devine bottleneck.

## Unde stau datele: gateway de casă prin consistent hashing (DECIS)

Fiecare grup de prieteni are un **gateway de casă**, calculat local de orice nod:

```
casa(grup) = primul nod de pe inel cu hash >= hash(grupId)
```

- Hash FNV-1a, **16 noduri virtuale** per gateway, inelul construit din lista de gateway-uri active (din link-state).
- Flux: telefonul A se conectează la G7 → G7 trimite locația criptată spre casa grupului (ex. G143)
  pe cel mai scurt drum → G143 o salvează și răspunde cu locațiile celorlalți membri → G7 → telefon.
- **Nu există registru „telefon → gateway”.** Schimbarea gateway-ului de către telefon nu costă nimic:
  următorul pachet pleacă de la noul gateway spre aceeași casă.
- Memoria și traficul sunt împărțite egal (~1/N din grupuri per gateway). Fără punct central de eșec.
- Dacă pică casa: inelul se recalculează și grupul trece pe următorul nod. Datele sunt **soft state**:
  se refac singure în cel mult un ciclu de update, fiindcă telefoanele retrimit periodic.
- Cost acceptat: pachetul face drumul până la casă și înapoi chiar dacă prietenul e la același gateway.
- Dacă rețeaua se rupe în bucăți, fiecare bucată își face propriul inel din nodurile pe care le vede.

## Partea telefon ↔ gateway (interfața cu rețeaua)

- Serviciu BLE **Nordic UART** (NUS): `6e400001-…` serviciu, `6e400002-…` RX (write), `6e400003-…` TX (notify).
  Toate gateway-urile au exact același GATT.
- **Fără pairing / fără securitate BLE.** Securitatea e la nivel de aplicație (criptare end-to-end).
- **Conexiuni scurte** (nu permanente): la fiecare 30–60 s telefonul scanează, alege gateway-ul,
  se conectează, scrie locația, primește răspunsul, se deconectează (< 3 s).
  Motiv: NimBLE pe ESP32 ține implicit 3 și maxim ~9 conexiuni simultane; cu ~150 telefoane/gateway
  conexiunile permanente nu merg.
- **Mod focus** (tap pe un prieten): cerere de update rapid (3–5 s, ~2 min) trimisă prin casa grupului.
  Telefonul prietenului o primește la următorul lui ciclu, deci primul update poate întârzia un ciclu.
- Alegerea gateway-ului: scor = −pierdere + 10·log10(rata anunțuri) − k·încărcare − penalizare eșecuri,
  unde pierdere = puterea de emisie anunțată de gateway − RSSI median.
  Gateway-ul pune în manufacturer data: ID (2 B), putere emisie (1 B), încărcare (1 B).

### Protocolul binar (cum e implementat în firmware și în aplicația de test)

Toate valorile little endian.

- Cereri pe RX:
  - `0x01 LOC`: `0x01 | gid(8) | mid(4) | blob(0–48)`
  - `0x02 FOCUS`: `0x02 | gid(8) | mid(4) | mid_prieten(4)` – exact 17 B; locația proprie nu se salvează.
- Răspunsuri pe TX (telefonul negociază MTU 247):
  - `0x81 MEMBRI`: `0x81 | part(1) | ultim(1) | focusSec(2) | n(1) | n × { mid(4) | vârstă_sec(2) | len(1) | blob[len] }`.
    Fără număr total de părți: se adună până la `ultim = 1`. Telefonul nu apare în listă.
    Fiecare intrare are vârsta locației; **aplicația** decide cum o afișează (normal sub ~1 min,
    gri / „ultima poziție cunoscută” peste). Casa păstrează locația 3 min de la ultimul update;
    cât timp membrul e ținta unui focus activ, o păstrează și o trimite până la finalul focusului,
    chiar dacă e mai veche (NOU, 12.12: motiv – un prieten care nu mai trimite e exact cazul în care
    ultima poziție cunoscută contează). O parte are cel mult ~227 B de intrări
    (≈ 9 membri cu blob de 16 B; nu 4, cum s-a presupus inițial).
    *Plafonul fix presupune MTU 247 – pe iPhone nu încape; vezi „Platforma iOS → MTU”.*
  - `0x82 EROARE`: `0x82 | cod(1)`: 1 casa inaccesibilă, 2 casa n-a răspuns în 3 s, 3 cadru invalid, 4 gateway ocupat.
- Advertising: UUID NUS + manufacturer data `FF FF | id(2) | putere_dBm(int8) | încărcare(uint8)`
  (încărcare = cereri/minut, plafonată la 255); scan response: numele `FestGW-XXXX`.
  Interval de advertising fix: 100 ms (mai multe citiri RSSI pentru mediană).
- (NOU, 12.12) **Poziția gateway-ului** pentru localizarea după RSSI, în scan response, ca **service data**
  UUID16 `0xFFF0` (valoare de test): `lat(int32, grade×10⁷) | lon(int32, grade×10⁷) | h(uint8, dm) | versiune_hartă(uint8)`
  = 10 B. Lipsește dacă poziția nu e setată. Nu e manufacturer data, pentru că Android păstrează o singură
  intrare per ID de companie (`FF FF` e deja în advertising). Telefonul o citește la scanare (scanare **activă**),
  fără conectare, și o ține în cache. Se setează o dată, la montare: `P <lat> <lon> [h_m]` (prin BLE:
  `P <pin> ...`, PIN din `ADMIN_PIN`), salvată în NVS; `M <n>` = versiunea hărții.
- `gid` = primii 8 B din SHA-256 al cheii de grup din QR (opaci pentru gateway). `mid` = 4 B aleatori,
  generați o dată la instalare.
- Blob (opac pentru gateway), format curent, 16 B: `mid(4) | lat(int32, grade×10⁷) | lon(int32, grade×10⁷) | timestamp(uint32, s Unix)`.
  Cu AES-GCM: `nonce(12) | text criptat(16) | tag(16)` = 44 B.
- Telefonul: timeout 4 s; renunță la gateway-ul curent imediat dacă nu mai apare la scanare sau
  dacă conectarea a eșuat; eroarea 4 → încearcă alt gateway; erorile 1/2/3 nu se rezolvă schimbând gateway-ul.
- Interval: 30–60 s; 3–5 s cât timp răspunsul are `focusSec > 0` sau cât timp telefonul însuși a pornit un FOCUS (2 min).

### Histerezis la schimbarea gateway-ului (anti ping-pong)

Telefonul **nu trece pe alt gateway doar pentru că a ieșit mai bun la o singură scanare**. În mulțime, RSSI-ul
fluctuează cu ±5–10 dB de la un pachet la altul (corpuri, reflexii), așa că un telefon aflat la granița dintre
două gateway-uri ar sări între ele la fiecare ciclu (ping-pong): conectări ratate, baterie consumată, trafic inutil.

Regula: telefonul rămâne pe gateway-ul curent până când un alt gateway are scorul mai bun cu **cel puțin 5 dB**,
la **două scanări consecutive**. RSSI-ul folosit în scor e **mediana** citirilor din fereastra de scanare (1–2 s),
nu ultima valoare.

```
dacă scor(candidat) ≥ scor(curent) + 5 dB  la 2 scanări la rând  → schimbă pe candidat
altfel                                                            → rămâi pe gateway-ul curent
```

Excepții, când telefonul schimbă imediat, fără histerezis:
- conectarea la gateway-ul curent a eșuat (încearcă direct următorul din clasament);
- gateway-ul curent nu mai apare deloc la scanare.

Pragul de 5 dB e un punct de pornire: se ajustează după testele în mulțime. Mai mare = mai puține schimbări,
dar telefonul rămâne mai mult pe un gateway suboptim; mai mic = reacție mai rapidă, dar risc de ping-pong.

Observații din teste (NOU): cu o fereastră de 1,5 s, Android a raportat uneori doar 1–3 anunțuri per gateway,
iar termenul `10·log10(rată)` sărea cu ±5 dB între scanări → ping-pong de 2 ori în 20 s chiar cu histerezis.
Rezolvat în aplicația de test cu **fereastră de 2 s** (10–25 de anunțuri per gateway) și **rata mediată
exponențial între scanări** (0,6·vechi + 0,4·nou). Atenție și la limita Android: **max 5 porniri de scanare
în 30 s**, a 6-a e ignorată în tăcere → în mod focus scanarea rămâne pornită între cicluri.

## Securitate

- **Criptare end-to-end pe grup**: cheia grupului se schimbă prin cod QR când prietenii se adaugă;
  telefonul criptează (ex. AES-GCM). Gateway-urile văd doar un ID de grup anonim și octeți criptați.
- Payload-uri mici: o locație ≈ 16 B în clar (ID, lat ×10⁷ int32, lon ×10⁷ int32, timestamp), 30–40 B criptată.

## Starea actuală a firmware-ului (actualizat 10.12.2026)

`src/main.cpp`, același cod pe toate plăcile, fără configurare (opțional `NODE_ID`):
- nume BLE `FestGW-XXXX` din ultimii 2 octeți ai MAC-ului;
- **HELLO** la ~2,5 s (±300 ms), **ETX** = 1/(df·dr) pe fereastră de 10 HELLO-uri, vecin mort după 10 s;
- **LSA** cu flooding + dedup după secvență (`boot << 16 | contor`), la schimbare (min 2 s), la schimbări de cost
  > 30% (min 10 s) și reîmprospătare la 3 min; sincronizarea bazei LSA către vecinii noi; **Dijkstra**;
- **DATA unicast** hop cu hop, TTL 32;
- **casa grupului**: inel FNV-1a cu 16 noduri virtuale, intrări soft state (3 min), focus 2 min;
- NUS cu conexiuni scurte (închise după 10 s), protocolul binar de mai sus, timeout cerere 3 s, max 8 cereri în curs;
- advertising cu manufacturer data (id, putere, încărcare);
- mod text pentru teste (`L`, `F`, `S`, `X <id>` pentru simularea nodurilor din afara razei);
- (12.12) poziția gateway-ului în NVS + scan response (`P`, `M`), advertising la 100 ms;
- callback-urile BLE / ESP-NOW doar pun în cozi FreeRTOS; procesarea e în `loop()`.

Ce NU e implementat încă: criptarea, releele / semnalul pasiv al telefoanelor (vezi mai jos).

Neconcordanță cunoscută: modul text calculează `gid = fnv64(nume grup)`, aplicația `gid = SHA-256(cheie)[0..8]`
→ un telefon și Serial Monitor-ul cu același nume de grup **nu** ajung în același grup.

## Rezultate din simulări

Simulator interactiv în browser (aceleași algoritmi, radio aproximat după distanță) + ns-3 3.44
(802.11 ad-hoc, OLSR real, LogDistance exponent 3, sensibilitate tip ESP32; telefoanele modelate ca trafic la gateway).

- Rază calibrată în ns-3: **~100–110 m la 1 Mbps**, **~60–70 m la 24 Mbps** (exponent 3 e pesimist; cu vizibilitate directă e mai mult).
- **200 gateway-uri, 30.000 telefoane, update la 30 s, 1 Mbps: canal saturat**, doar ~8% din cereri primesc răspuns.
  → rata implicită ESP-NOW de 1 Mbps NU ajunge la scară mare.
- Aceeași configurație la **24 Mbps** (rulare scurtă, 10 s de trafic): ~73% dus-întors reușite, p95 ~1,6 s → încă aglomerat.
- Celelalte scenarii (24 Mbps cu 60 s, 100 și 300 de gateway-uri) nu s-au terminat – de rerulat.

Concluzii de aplicat: rată PHY mai mare (`esp_wifi_config_espnow_rate` / rate config per peer),
interval de update mai lung, eventual mai multe canale sau legături prin cablu în zonele centrale.

## Rezultate din teste reale – 10.12.2026 (NOU)

3 gateway-uri (C2F0, CA00, CAB4) pe birou, 2 telefoane Android (Huawei SNE-LX1 / Android 10, Samsung S23),
aplicația de test din `android-test/` (alt repo, la Alex).

| Măsurătoare | Valoare |
|---|---|
| Cicluri reușite (S23) | 39 / 39; 1 conectare eșuată, reîncercată imediat pe alt gateway |
| Erori 0x82 / timeout-uri | 0 / 0 |
| Conectare + MTU + notificări + cerere + răspuns | ~1,1–1,5 s |
| Răspunsul casei după scrierea cererii | 40–200 ms |
| Ciclu complet cu scanare de 2 s | ~3,2 s; ~1,1 s în mod focus (scanare continuă) |
| Fluctuația medianei RSSI între scanări, telefon nemișcat | 5–9 dB |
| Pierdere totală gateway → S23 la ~1–2 m | ~60 dB (+9 dBm emis, −51 dBm primit) |

Verificat cap-coadă: prietenul apare cu locația și distanța; FOCUS funcționează în ambele direcții
(vechimea locației prietenului scade de la ~30 s la ~6 s).

Probleme găsite:
- **GPS în interior**: precizie raportată ±11 … ±71 m → distanță afișată 38 m între telefoane aflate alături.
  Calculul e corect; coordonatele sunt greșite. Vezi „Localizare în interior”.
- **Aplicația în fundal**: EMUI (Huawei) a oprit trimiterea după stingerea ecranului.
  Aplicația finală are nevoie de foreground service (Android) / moduri de fundal (iOS).

## Raza BLE, montarea și densitatea gateway-urilor (NOU)

„Bluetooth = 10 m” e un mit (clasa 2 de la Bluetooth clasic). Raza BLE vine din bugetul de legătură.

Notație: **[DS]** = datasheet, **[M]** = măsurat de noi, **[P]** = presupus, de verificat.

- Sensibilitate ESP32 BLE: **−97 dBm** [DS], definită la ~30% pachete pierdute.
- Prag de lucru: **−90 dBm** [P]; rezervă pentru fluctuații: **10 dB** [M: 5–9 dB]
  → semnalul **median** trebuie să fie **≥ −80 dBm** pentru conexiuni sigure.
- Pierdere în spațiu liber la 2,44 GHz: `PL(d) = 40,2 + 10·n·log10(d)` dB; n = 2 în spațiu liber, 2,5–3,5 cu obstacole.
- Sensul critic e **telefon → gateway**: telefonul emite probabil 0…+10 dBm [P], gateway-ul +9 dBm.
  **Amplificarea emisiei gateway-ului nu ajută** (telefonul l-ar auzi, dar gateway-ul nu l-ar auzi înapoi).

Rază pentru telefon → gateway, telefon 0 dBm, antene 0 dB, n = 2, gateway sus (formula: `d = 10^((39,8 − L)/20)`):

| L = pierdere prin corpul purtătorului [P] | Rază |
|---|---|
| 0 dB | 98 m |
| 6 dB | 49 m |
| 12 dB | 25 m |
| 20 dB (buzunar) | 10 m |

**Atenție:** măsurătoarea de pe birou (60 dB la ~1–2 m, unde spațiul liber dă ~44 dB) arată ~16 dB pierderi
suplimentare (antene, orientare, calibrare RSSI). Dacă se aplică și pe sensul invers, razele reale sunt de
până la ~6× mai mici decât în tabel. **Razele trebuie măsurate**, nu calculate (vezi „Probleme deschise”).

Concluzii:
- **Înălțimea contează mai mult decât distanța.** Gateway la 8 m, telefon la 10 m de stâlp: distanța
  crește de la 10 la 12,8 m (+2 dB), dar semnalul trece doar prin ultimul ~1 m de mulțime în loc de 10–20 de
  corpuri (zeci de dB). Puncte de montare existente la festival: turnul FOH, turnurile de delay, stâlpi de
  lumini, schelele ecranelor, corturile.
- **Antenă externă** (ESP32-WROOM-32U / S3-WROOM-1U + antenă 2,4 GHz): câștigul se aplică în **ambele
  sensuri**, deci ajută exact sensul slab. +6 dB ≈ rază ×2 în spațiu liber. Limita UE: **20 dBm EIRP**
  (9 dBm + 9 dBi OK; la antene mai mari se scade puterea de emisie, câștigul la recepție rămâne).
  Antenele omni verticale emit slab direct în jos → pentru montaj sus, antene înclinate / panel spre public.
- În producție: chip BLE dedicat cu amplificator de recepție (ex. nRF52840 + FEM) pentru câțiva dB în plus.
- BLE Coded PHY (Long Range) respins: iPhone nu îl suportă, ESP32 clasic nici atât.
- **Densitatea gateway-urilor o dă capacitatea, nu doar raza.** Conexiune ~1,1 s [M], 3–9 conexiuni
  simultane → ~3–8 cereri/s → ~100–240 telefoane/gateway la 30 s. La 2–4 oameni/m² și 10% utilizatori [P]:
  un gateway acoperă ~400–750 m² → **~20–30 m** între gateway-uri în fața scenei; **~40–60 m** în zone rare
  (limitat de rază); legăturile ESP-NOW dintre gateway-uri (~100 m) nu sunt limita.

## Localizare în interior după gateway-uri – PROPUNERE (NOU)

GPS-ul în interior are 20–70 m eroare (măsurat: ±56–71 m pe Huawei). Gateway-urile sunt fixe, cu poziții
cunoscute → telefonul își poate estima poziția din RSSI-ul pe care îl măsoară oricum la scanare.

- Distanță: `d = 10^((P_1m − RSSI_median) / (10·n))`, cu `P_1m` și `n` calibrate (telefonul la 1 m și la 10 m de o placă).
- Poziție: cele mai mici pătrate ponderate (gateway-urile apropiate contează mai mult), filtrată (Kalman / EWMA).
- Sursa: GPS dacă precizia < ~10 m, altfel estimarea din gateway-uri.
- Așteptat: **2–4 m** în interiorul poligonului format de gateway-uri, la ≤ ~10 m de ele; 5–8 m la margini.
  Eroarea crește cu distanța (±40–60% din distanță la ±5 dB zgomot), deci pentru localizare gateway-urile
  trebuie să fie dese (~10 m), spre deosebire de comunicare.
- Diferențe între modele de telefon de 3–6 dB → calibrare per telefon (10 s, la 1 m de o placă).
- Validare: puncte marcate pe podea la poziții cunoscute → eroare medie măsurată, pentru juriu.

## Relee: detecție colaborativă, ca la Find My – PROPUNERE (NOU)

**Ce schimbă:** decizia „Telefoanele NU sunt noduri de rețea / nu există P2P”. **De ce:** un telefon în
buzunar, în mijlocul mulțimii, poate rămâne în afara razei oricărui gateway (rază estimată ~10 m în buzunar,
vezi tabelul), iar gateway-urile nu pot fi montate din 10 în 10 m.

**Ce NU schimbă:** telefoanele **nu rutează nimic**, nu se conectează între ele și nu trimit pachete unul
altuia. Tot traficul de date rămâne telefon → gateway → casa grupului. Formulare propusă pentru regulă:
„Telefoanele NU sunt noduri de rețea și nu rutează nimic. Excepție: emit un semnal BLE pasiv, iar alte
telefoane pot raporta că l-au auzit.”

Mecanism (un singur salt):
1. Fiecare telefon emite permanent un **semnal BLE mic** (advertising neconectabil) cu identitatea lui.
2. Toate telefoanele scanează oricum după gateway-uri; notează și semnalele altor telefoane (`gid`, `mid`, RSSI, momentul).
3. La ciclul lui normal, telefonul-releu atașează **câteva observații** (max 3, cele mai recente / cele mai puternice).
4. Casa grupului observat salvează „membrul M văzut lângă poziția releului, la RSSI X, acum T s”,
   marcat **prin releu**. O locație directă mai nouă are prioritate.
5. **Cărarea observației**: dacă releul nu are gateway în rază, păstrează observația ~2 min și o trimite
   când ajunge el lângă un gateway (ca Find My).

De ce un singur salt: semnalul din buzunar ajunge ~10 m, iar releul ținut în mână ajunge la un gateway
montat sus de la ~25 m → un singur salt acoperă orice punct aflat la ≤ ~35 m de un gateway. Fiecare salt în plus
adaugă ~±10 m eroare de poziție, iar numărul de mesaje crește exponențial (fiecare telefon aude 15–30 de altele).
Extensie posibilă, **nu pentru prima versiune**: al doilea salt cu TTL = 2, retransmis doar de telefoanele fără
gateway, o singură observație per semnal, expirare 1–2 min.

Schiță de format (de stabilit cu Rareș):
- **Semnalul telefonului**: manufacturer data `FF FF | 0xFB (marcaj „telefon”) | gid(8) | mid(4)` = 15 B
  (încape în 31 B cu flags). Gateway-urile au doar 4 B după `FF FF` → se deosebesc după lungime + marcaj.
  *Format alternativ, compatibil cu iPhone-urile ca relee (UUID de serviciu + `gid6 | mid2`): vezi
  „Platforma iOS → Semnalul telefonului”.*
- **Cerere nouă `0x03 SIGHT`** (în aceeași conexiune, după 0x01):
  `0x03 | n(1) | n × { gid(8) | mid(4) | rssi(int8) | vârstă_sec(uint16) } | blob_releu(0–48)`,
  unde `blob_releu` = locația releului. Gateway-ul trimite câte un DATA către casa fiecărui `gid` observat.
  Răspuns: `0x83 | acceptate(1)`.
- **Marcarea în 0x81**: bitul 7 din `len` = 1 → intrare prin releu (`len` real ≤ 48 încape în 7 biți).
  Aplicația o afișează ca „poziție aproximativă, prin releu, ±10 m”.

Probleme de rezolvat:
- **Confidențialitate**: un `gid`/`mid` fix în semnal permite urmărirea unei persoane cu orice scanner.
  În producție: ID rotit la câteva minute, derivat din cheia grupului. Rutarea spre casă trebuie atunci
  regândită (casa nu mai poate fi derivată din ID-ul rotit fără cheie) – deschis.
- Locația releului ajunge, necriptată pentru grupul observat, la casa acelui grup (inerent, ca la Find My).
- **iOS**: nu permite manufacturer data în advertising (doar nume local + UUID-uri de serviciu) și limitează
  puternic advertising-ul în fundal. Android: fără probleme. Pentru demo se testează pe Android.
  Detalii și variante: „Platforma iOS – OPȚIONAL”.

### Radar (căutarea în ultimii 10–20 m) – PROPUNERE (NOU)

Folosește **același semnal** al telefonului; nu cere nimic de la gateway-uri. Telefonul care caută ascultă
direct semnalul prietenului și afișează puterea + tendința (te apropii / te depărtezi), cu bip/vibrație.
Direcție aproximativă: rotire 360° cu telefonul în față – corpul blochează semnalul din spate.
Motive: precizia hărții (±5–10 m) nu ajunge într-o mulțime (10 m ≈ 50–100 de oameni); merge fără rețea;
e și testul care confirmă că telefoanele se aud între ele (premisa releelor).

## Platforma iOS – OPȚIONAL (NOU, 11.12.2026)

> **Se face doar după ce aplicația Android e gata și demo-ul (11.12, 20:00–22:00) a trecut.**
> Nimic din partea Android nu așteaptă după iOS. Codul Swift îl scrie Claude după specificația din acest
> fișier; echipa compilează în Xcode, rulează pe iPhone și trimite înapoi erorile de compilare și logurile.

Precondiții:
- **Mac + Xcode + iPhone fizic** (simulatorul iOS nu are Bluetooth).
- Cont Apple gratuit ajunge pentru instalarea pe propriul telefon; aplicația expiră după **7 zile** →
  reinstalată chiar înainte de prezentare. Pe iPhone trebuie activat **Developer Mode** (cere repornire).
- `Info.plist`: `UIBackgroundModes` = `bluetooth-central`, `NSBluetoothAlwaysUsageDescription`.
- Ar ajuta ca Claude să primească codul aplicației Android (`android-test/`) și `src/main.cpp`,
  ca logica să fie identică pe ambele platforme.

### Ce poate și ce nu poate iPhone-ul

| Rol | iPhone | Observații |
|---|---|---|
| Client normal (telefon → gateway, `0x01`/`0x02`) | da | ca Android, cu fixul de MTU de mai jos |
| Releu (aude semnalele Android și trimite `0x03`) | da | în prim-plan normal; în fundal doar după UUID-uri cunoscute, mai rar |
| Radar (ascultă direct semnalul prietenului) | da, în prim-plan | prietenul trebuie să fie pe Android |
| Emițător (să fie auzit de alții) | **nu, în fundal** | vezi mai jos |

De ce iPhone-ul nu poate emite semnalul în fundal: iOS nu permite manufacturer data, iar în fundal mută
UUID-urile de serviciu într-o zonă „overflow” cu format nedocumentat, pe care o găsește doar alt iPhone care
caută exact acel UUID. Variante pentru producție, **nedecise**:
1. **Gateway-ul (sau un Android) recunoaște tiparul fix din overflow și se conectează scurt la iPhone**
   ca să citească ID-ul dintr-o caracteristică GATT (așa a făcut aplicația NHS). Dacă se conectează un
   Android, e o conexiune telefon–telefon → schimbă regula „fără P2P”. Risc: tiparul se schimbă dacă și
   alte aplicații de pe iPhone fac advertising în fundal.
2. **Biblioteca Herald** (open source, făcută pentru contact tracing): Android-urile transmit payload-urile
   între iPhone-uri; detecția directă iPhone–iPhone se bazează pe un comportament iOS nedocumentat
   (monitorizare locație + beacon ranging) → risc să se strice la actualizări iOS.
3. **Brățări BLE de la organizator** – cea mai robustă; potrivită cu modelul B2B (festivalurile dau deja
   brățări). Gateway-urile aud brățara direct, fără releu; la încheietură pierde mai puțin prin corp; putere
   de emisie cunoscută → ajută localizarea. Costuri: brățara (câțiva euro [P]), bateria, legarea de grup (QR pe brățară).

Pentru hackathon: iPhone = client + releu în prim-plan + radar în prim-plan; semnalul pasiv se demonstrează
pe Android. Juriului i se spune deschis limita iOS și soluția din producție (varianta 3, eventual + 1).

### Semnalul telefonului în format compatibil cu iPhone – PROPUNERE

iPhone-ul din fundal găsește doar pachete cu un **UUID de serviciu** cunoscut (diferit de NUS, generat cu
`uuidgen`). Un UUID de 128 biți ocupă 18 B din 31, deci formatul din „Relee” (15 B de date) nu încape.
Fiecare câmp din advertising e `lungime(1) | tip(1) | date`:

```
11 07 <UUID semnal telefon, 16 B>      = 18 B   07 = listă completă de UUID-uri de 128 biți
0B FF  FF FF  <gid6> <mid2>            = 12 B   FF = manufacturer data; FF FF = ID companie de test
                                total   30 B   fără flags (advertising neconectabil)
```

- Marcajul `0xFB` dispare (îl înlocuiește UUID-ul); `gid` scurtat la **6 B** (48 biți ajung pentru zecile de
  mii de grupuri ale unui festival), `mid` la **2 B** (ajunge într-un grup de câțiva prieteni).
- Consecințe în firmware: casa grupului se calculează din **primii 6 B ai `gid`** peste tot (inclusiv la
  `0x01`), altfel observația și locația directă ajung pe gateway-uri diferite. Intrările din `0x03 SIGHT` devin
  `gid6(6) | mid2(2) | rssi(int8) | vârstă_sec(uint16)` = 11 B.
- Android (emițător): `setConnectable(false)`, `ADVERTISE_MODE_BALANCED` (~250 ms – iPhone-ul din fundal
  scanează rar), `ADVERTISE_TX_POWER_HIGH`, fără nume, fără putere TX, în foreground service.
- iOS (releu): `scanForPeripherals(withServices: [UUID semnal, UUID NUS])` – în fundal scanarea cu `nil` nu
  returnează nimic; duplicatele sunt comasate → scanarea repornită la fiecare ciclu.
- **Recomandare (de confirmat cu Rareș):** chiar dacă iOS nu se face, semnalul Android se poate implementa
  direct în acest format (același efort), ca să nu fie refăcut mai târziu.
- De testat înainte de cod:
  1. pachetul construit în **nRF Connect → Advertiser** pe Android; verificat în octeții bruți ≤ 31 B și fără flags;
  2. aplicație iOS minimă care doar loghează descoperirile, în prim-plan și cu ecranul stins;
  3. dacă iOS livrează **manufacturer data** în fundal (nu doar UUID-ul); dacă nu → `gid6 | mid2` mutat în
     service data sau în scan response.

### MTU – fix necesar în firmware înainte de iOS

Aplicația iOS **nu poate cere MTU 247**; iOS îl negociază singur (adesea ~185 → 182 B pe notificare).
Părțile `0x81` de ~227 B de intrări nu ar încăpea într-o notificare → răspunsuri trunchiate.

Fix (doar în firmware; protocolul nu se schimbă, Android neafectat):
- la construirea răspunsului: `maxPayload = getPeerMTU(conn) − 3`, din care **6 B antet**
  (`0x81 | part | ultim | focusSec(2) | n`); intrările (`7 + len` B fiecare) se adaugă cât încap;
- cu blob criptat de 44 B (51 B/intrare): 4 membri/parte la MTU 247, 3 la MTU 185;
- grup fără alți membri → o parte goală cu `ultim = 1` (telefonul primește mereu răspuns);
- buffer de 256 B (acoperă și iPhone-uri care negociază MTU mai mare); verificat rezultatul `notify()`
  (coada NimBLE se poate umple la mai multe părți la rând); numele exact `getPeerMTU` de verificat în NimBLE 2.x.
- Test fără iPhone: aplicația Android cu `requestMtu(185)` și `requestMtu(100)`, 5–6 membri în grup.
- **Se pune pe plăci doar după demo**, după ce versiunea folosită la demo e salvată; apoi verificat că Android merge la fel.

### Plan pentru noaptea de după demo (estimare)

Codul Swift poate fi scris de Claude **în timpul** lucrului la Android, ca noaptea să fie doar compilare și teste.

| Interval | Ce se face | Siguranță |
|---|---|---|
| după demo | Rareș: fixul de MTU, testat cu Android | mare |
| 22:00–23:00 | proiect Xcode, semnare, Developer Mode, prima rulare | mare (dar aici se pierde timp prima dată) |
| 23:00–01:00 | client de bază: scanare, conectare NUS, `0x01 LOC`, prietenul + distanța | mare |
| 01:00–02:00 | scor cu histerezis, `0x02 FOCUS` | mare |
| 02:00–03:30 | releu în prim-plan (aude Android-urile, trimite `0x03`) | medie |
| 03:30– | teste în fundal (ecran stins) | incertă, depinde de iOS |

Dacă se ajunge doar la clientul de bază, demo-ul arată deja un iPhone și un Android care se găsesc prin
aceeași rețea de gateway-uri. Cel care prezintă dimineața ar trebui să doarmă câteva ore.

Respins pentru hackathon: rescrierea într-un framework cross-platform (ex. Flutter) – ar reface aplicația
Android care merge; emiterea semnalului cere oricum cod nativ pe Android, iar limitele iOS rămân.

## Probleme deschise / pași următori

1. Măsurat raza reală BLE și ESP-NOW **într-o mulțime** (mall, concert mic) – cel mai mare risc al proiectului.
   Procedură simplă (NOU): afară, RSSI median la 1 m și la 10 m → `n`; aceeași măsurătoare cu telefonul în
   buzunar → pierderea prin corp; apoi distanța la care apar conectări eșuate; cu placa pe masă vs. ridicată.
2. ~~Implementat protocolul link-state + consistent hashing~~ (făcut); de testat pe 3 ESP-uri în linie
   (ESP1 și ESP3 să nu se vadă direct – comanda `X <id>`), plus căderea casei grupului (timp de refacere).
3. Rerulat scenariile ns-3 rămase; testat rate PHY și intervale.
4. Comportamentul aplicației pe iPhone în fundal (bluetooth-central + location, iBeacon pentru trezire).
5. Capacitatea canalului în zona centrală (trafic de tranzit mai mare).
6. (NOU) Decis și implementat releele (`0x03`) și radarul; trecut în acest fișier ca DECIS sau respins.
7. (NOU) Aliniat `gid` între modul text (fnv64) și aplicație (SHA-256).
8. (NOU) Decis dacă blob-ul include precizia GPS (ex. +2 B, metri) pentru cercul de incertitudine pe hartă.
9. (NOU, 11.12) Fixul de MTU în firmware (`0x81` împărțit după MTU-ul negociat) – necesar pentru iOS, după demo.
10. (NOU, 11.12) Decis formatul semnalului telefonului: cel din „Relee” (`0xFB`, doar Android) sau cel
    compatibil cu iPhone (UUID + `gid6 | mid2`).
11. (NOU, 11.12, OPȚIONAL) Aplicația iOS – vezi „Platforma iOS”.

## Pentru pitch

„Rutare link-state inspirată din OLSR, cu metrică ETX, peste ESP-NOW, plus distribuirea grupurilor prin
consistent hashing – fără punct central de eșec. Telefoanele se conectează scurt, prin BLE, la cel mai apropiat gateway.”

(NOU, dacă releele și radarul sunt adoptate:) „Gateway-urile montate sus acoperă mulțimea; unde nu ajung,
telefoanele din jur raportează că te-au auzit, ca la Find My – fără ca telefoanele să devină routere.
Pentru ultimii metri, radarul te duce direct la prieten.”
Răspuns pregătit la „de ce nu mesh între telefoane?”: după 2 salturi poziția are ±20 m eroare, iar numărul de
mesaje crește exponențial cu fiecare salt.
(NOU, dacă juriul întreabă de iPhone:) „iOS nu lasă aplicațiile să emită date în fundal – de aceea în
producție semnalul vine de la brățara festivalului, iar iPhone-ul rămâne client și releu.”

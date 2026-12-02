# esphome-pn5180

ESPHome external component pro NFC čtečky **NXP PN5180**: čte **jen UID** karet ISO14443A
(MIFARE Classic/Ultralight/NTAG/DESFire, platební karty…) a ISO15693 (ICODE, Tag-it, NFC-V),
protokol pozná sám. Na jedné SPI sběrnici může být víc čteček, každá má vlastní NSS, BUSY a RST
a vlastní textový senzor v Home Assistantu.

Testováno na **Waveshare ESP32-S3-Nano** (ESP32-S3R8, 16 MB flash) se 3× PN5180 (firmware 4.0), ESPHome 2026.11.2
a ESP-IDF 5.5.6 – výsledky v [TESTING.md](TESTING.md).

## Vlastnosti

- nativní ESPHome API: `spi::SPIDevice` na sdílené sběrnici `spi:`, `text_sensor`, `binary_sensor`,
  automatizace `on_tag` / `on_tag_removed`
- automatická detekce protokolu ISO14443A → ISO15693 (protokol posledně nalezené karty jde první)
- UID 4, 7 i 10 bajtů (kaskádová antikolize), ISO15693 UID 8 bajtů (zobrazeno od MSB, `E0…`)
- nic nečte z paměti karty, nic nezapisuje (žádné NDEF, žádná autentizace)
- **čtečky se střídají**: pole (RF) je zapnuté vždy jen u jedné čtečky, takže se antény neruší
- UID se publikuje **jen při změně**; po odebrání se smaže až po `clear_after` (karta, která leží na
  čtečce, se nepublikuje znovu a krátký výpadek čtení ji nesmaže)
- telefony a karty s náhodným UID (4 B, začíná `08`) se počítají jako jedna karta – jinak by každé
  skenování publikovalo nové UID
- neblokuje hlavní smyčku: dlouhá čekání (LOAD_RF_CONFIG, RF_ON, ochranná doba pole, odpověď
  ISO15693, reset a boot) jsou stavy, které `loop()` jen kontroluje; jednotlivé krátké čekání na BUSY
  je omezené na 2 ms
- chyba komunikace (BUSY nereaguje, divná odpověď) → hardwarový reset přes RST; nepřipojená čtečka
  se zkouší znovu s rostoucí pauzou (0,5 s … 30 s) a ostatní čtečky běží dál

## Zapojení (Waveshare ESP32-S3-Nano)

Navržené GPIO jsem ověřil podle oficiálního pinoutu a schématu Waveshare: všechny jsou vyvedené na
lištu, nejsou to strapping piny (0, 3, 45, 46), nekolidují s USB (19/20), UART0 (43/44) ani s octal
PSRAM (33–37). Zapojení je tedy použitelné beze změny.

| Signál | Lišta / GPIO | PN5180 #1 | PN5180 #2 | PN5180 #3 |
|---|---|---|---|---|
| SCK  | D13 / GPIO48 | ✔ | ✔ | ✔ |
| MOSI | D11 / GPIO38 | ✔ | ✔ | ✔ |
| MISO | D12 / GPIO47 | ✔ | ✔ | ✔ |
| NSS  | | D4 / GPIO7 | D7 / GPIO10 | D10 / GPIO21 |
| BUSY | | D3 / GPIO6 | D6 / GPIO9 | D9 / GPIO18 |
| RST  | | D2 / GPIO5 | D5 / GPIO8 | D8 / GPIO17 |
| 3V3, 5V, GND | | ✔ | ✔ | ✔ |

Poznámky:
- GPIO48 (SCK) zároveň spíná na desce „SCK LED“ – při skenování bliká, to je v pořádku.
- Modul PN5180 potřebuje **5 V i 3,3 V** (5 V pro vysílač). Tři čtečky při zapnutém poli berou
  řádově 100+ mA každá, ale díky střídání je pole zapnuté vždy jen u jedné.
- Na BUSY doporučuji `pulldown: true` – nepřipojená čtečka se pak pozná okamžitě.
- Kabely SPI krátké; výchozí takt je 2 MHz (PN5180 zvládne až 7 MHz, `data_rate:` jde změnit).

## Konfigurace

```yaml
external_components:
  - source:
      type: git
      url: https://github.com/hireymage/esphome-pn5180
      ref: main
    components: [pn5180]

spi:
  clk_pin: GPIO48
  mosi_pin: GPIO38
  miso_pin: GPIO47

pn5180:
  - id: reader_1
    cs_pin: GPIO7
    busy_pin: { number: GPIO6, mode: { input: true, pulldown: true } }
    reset_pin: GPIO5
  - id: reader_2
    cs_pin: GPIO10
    busy_pin: { number: GPIO9, mode: { input: true, pulldown: true } }
    reset_pin: GPIO8
  - id: reader_3
    cs_pin: GPIO21
    busy_pin: { number: GPIO18, mode: { input: true, pulldown: true } }
    reset_pin: GPIO17

text_sensor:
  - platform: pn5180
    pn5180_id: reader_1
    name: "NFC čtečka 1 UID"
  - platform: pn5180
    pn5180_id: reader_2
    name: "NFC čtečka 2 UID"
  - platform: pn5180
    pn5180_id: reader_3
    name: "NFC čtečka 3 UID"
```

Kompletní příklad (Wi-Fi, API, OTA, binární senzor, tlačítko resetu čteček, `tag_scanned`):
[examples/nfc-3x-pn5180.yaml](examples/nfc-3x-pn5180.yaml). Testovací konfigurace bez Wi-Fi (log přes USB):
[examples/test-usb.yaml](examples/test-usb.yaml); test obnovy po chybě: [examples/test-faults.yaml](examples/test-faults.yaml).

S logem na úrovni DEBUG vypisuje každá čtečka každých 30 s statistiku (počet skenů, délka skenu,
nejdelší běh `loop()`, chyby).

### `pn5180:` (seznam, jedna položka = jedna čtečka)

| Klíč | Výchozí | Popis |
|---|---|---|
| `id` | – | ID čtečky, na které se odkazují senzory |
| `cs_pin` | povinné | NSS čtečky |
| `busy_pin` | povinné | BUSY čtečky (vstup) |
| `reset_pin` | povinné | RST čtečky (výstup, aktivní v nule) |
| `scan_interval` | `200ms` | jak často tato čtečka hledá kartu |
| `clear_after` | `1s` | jak dlouho smí karta chybět, než se UID smaže (musí být > `scan_interval`) |
| `protocols` | `[iso14443a, iso15693]` | které protokoly zkoušet |
| `uid_separator` | `""` | oddělovač bajtů UID (`"-"` → `04-A2-3B-…`) |
| `data_rate`, `spi_mode`, `spi_id` | 2 MHz, mode 0 | standardní volby SPI zařízení |
| `on_tag` | – | automatizace při nové kartě, `x` = UID |
| `on_tag_removed` | – | automatizace po smazání UID, `x` = UID odebrané karty |

### `text_sensor: platform: pn5180`

| Klíč | Výchozí | Popis |
|---|---|---|
| `pn5180_id` | – | čtečka |
| `type` | `uid` | `uid` = UID karty (prázdný řetězec = žádná karta), `protocol` = `ISO14443A`/`ISO15693` |

### `binary_sensor: platform: pn5180`

| Klíč | Výchozí | Popis |
|---|---|---|
| `pn5180_id` | – | čtečka |
| `uid` | – | bez něj: „nějaká karta přiložena“; s ním jen tato karta (`04A23B1C`, `04-A2-3B-1C` i `04:A2:…`) |

### Reset čtečky z automatizace

```yaml
- lambda: 'id(reader_1).request_reset();'
```

### Porovnání s očekávanou kartou

`id(reader_1).card_matches("235CDB13")` – `true`, dokud na čtečce leží karta s tímto UID.
`pn5180::uid_equals(a, b)` porovná dvě UID. Obě funkce ignorují velikost písmen a oddělovače
(`23-5c-db-13` = `235CDB13`), prázdné UID se nerovná ničemu. Příklad: pole v HA s očekávanou kartou
pro každou čtečku a melodie (RTTTL) pro správnou/špatnou kartu:

```yaml
text:
  - platform: template
    name: "PN5180 1 karta ID"
    id: card_1
    mode: text
    optimistic: true
    restore_value: true
    initial_value: ""

pn5180:
  - id: reader_1
    # ...
    on_tag:
      - lambda: |-
          id(my_rtttl).stop();
          id(my_rtttl).play(pn5180::uid_equals(x, id(card_1).state) ? id(rtttl_pass).state.c_str()
                                                                     : id(rtttl_error).state.c_str());

binary_sensor:
  - platform: template
    name: "PN5180 1 správná karta"
    lambda: 'return id(reader_1).card_matches(id(card_1).state);'
```

## Přidání komponenty přes webové rozhraní ESPHome (add-on / dashboard)

1. Repozitář je na https://github.com/hireymage/esphome-pn5180 (vlastní fork/kopie funguje stejně – adresář `components/pn5180` musí být v kořeni).
2. V ESPHome dashboardu: **+ NEW DEVICE** → pojmenuj → **ESP32-S3** → *Skip* (nebo otevři existující
   zařízení) → **EDIT**.
3. Do YAML vlož bloky `external_components`, `spi`, `pn5180`, `text_sensor` (viz výše nebo
   [examples/nfc-3x-pn5180.yaml](examples/nfc-3x-pn5180.yaml)), `url:` nech `https://github.com/hireymage/esphome-pn5180`.
   U desky nastav `board: esp32-s3-devkitc-1`, `flash_size: 16MB`, `framework: type: esp-idf`.
4. **SAVE** → **INSTALL**. Poprvé přes USB (*Plug into this computer* / *Manual download*), potom
   už přes Wi-Fi (OTA).
5. V Home Assistantu: *Nastavení → Zařízení a služby → ESPHome* → zařízení přijmout; objeví se
   tři senzory „NFC čtečka N UID“.

Bez gitu: zkopíruj adresář `components/pn5180` do konfiguračního adresáře ESPHome
(`/config/esphome/components/pn5180`, např. přes add-on *File editor* / *Samba*) a použij

```yaml
external_components:
  - source:
      type: local
      path: components
    components: [pn5180]
```

Po změně komponenty v gitu stačí v dashboardu *Clean Build Files* a znovu *Install*
(nebo `refresh: 0s` u `source`).

## Vyhodnocení existujících projektů (prosinec 2026)

| Projekt | Stav / struktura | Protokoly | ESP32-S3 / ESP-IDF | SPI a BUSY | Použitelnost v ESPHome |
|---|---|---|---|---|---|
| [dbmaxpayne/esphome_qalcosonicnfc](https://github.com/dbmaxpayne/esphome_qalcosonicnfc) (poslední commit 05/2026) | ESPHome external component (`PollingComponent`), uvnitř port knihovny ATrappmann PN5180-Library | jen **ISO15693** (čte vodoměr Axioma Qalcosonic) | ESP-IDF i Arduino; jedna čtečka | `spi::SPIDevice` (5 MHz), BUSY čeká smyčkou s `delay(1)` | jen jedna čtečka, jen ISO15693, blokující čekání → jako inspirace pro adaptér ATrappmann → ESPHome |
| [jef-sure/esp32-component-pn5180](https://github.com/jef-sure/esp32-component-pn5180) v0.8.3 (11/2026) | čistá ESP-IDF komponenta v C (`idf_component.yml`), host testy se simulátorem čipu, dobrá dokumentace | **ISO14443A** (kaskádové UID, antikolize více karet), **ISO15693** (inventory s antikolizí), MIFARE, NDEF, ISO-DEP | ESP-IDF ≥ 5.0.4 včetně 6.x, příklad pro ESP32-S3 | vlastní `spi_master` zařízení, NSS jako GPIO, BUSY handshake správně (čeká BUSY=1 před NSS=1); čekání **blokující** (timeout 500 ms, reset 100 ms) | nejkvalitnější implementace protokolů, ale přímo do ESPHome nejde: obchází ESPHome `spi:` (vlastní zařízení na sběrnici), blokuje volající úlohu → musela by běžet ve vlastní FreeRTOS úloze s předáváním výsledků; NDEF/MIFARE kód je pro „jen UID“ zbytečný |
| [ESP Component Registry: jef-sure/pn5180](https://components.espressif.com/components/jef-sure/pn5180) | totéž co výše (distribuce přes `idf.py add-dependency`) | – | – | – | ESPHome umí přidat IDF komponentu, ale problém s blokováním a vlastním SPI zařízením zůstává |
| [fargos.net doorEntry](http://www.fargos.net/doorEntry/doorEntry.html) (HTTPS má neplatný certifikát, přes HTTP funguje) | lokální ESPHome komponenta, `PollingComponent`, framework **Arduino** | jen **ISO15693** (`getInventory`) | Arduino framework, klasický ESP32; jedna čtečka | knihovna ATrappmann přes Arduino `SPI`, blokující; kód musí volat `esp_task_wdt_reset()`, pole trvale zapnuté | zastaralý přístup, bez ISO14443A, bez více čteček; ukázka, jak publikovat UID do HA |

**Závěr:** žádný projekt nesplňuje „3 čtečky + ISO14443A i ISO15693 + nativní ESPHome SPI + neblokující
smyčka“. Proto je tu vlastní lehký driver nad `spi::SPIDevice`: protokolové sekvence (BUSY handshake,
LOAD_RF_CONFIG, WUPA/antikolize/SELECT, ISO15693 inventory, reset a boot) jsou převzaté z
jef-sure (MIT) a z datasheetu, ale přepsané jako stavový automat pro ESPHome `loop()`, s časovým
multiplexem čteček a jen pro čtení UID.

## Architektura

```
loop() čtečky N                             statický „RF token“ (jen jedna čtečka má pole)
 IDLE ──(scan_interval uplynul && token volný)──► vezmi token
   │  LOAD_RF_CONFIG (ISO14443A 0x00 / ISO15693 0x0D) ── čekej BUSY=0 (asynchronně)
   │  RF_ON (s RF collision avoidance)                ── čekej BUSY=0 (asynchronně)
   │  ochranná doba 7 ms (karta se nabije)            ── neblokující
   │  ISO14443A: WUPA → antikolize/SELECT CL1..CL3 (každý rámec < 1 ms, synchronně)
   │  ISO15693: INVENTORY 1 slot (odpověď ~6 ms, asynchronně), při kolizi maska po bitech
   │  RF_OFF                                           ── čekej BUSY=0 (asynchronně)
   │  (nic nenalezeno → druhý protokol)
   └─► uvolni token, vyhodnoť přítomnost (publikace jen při změně / po clear_after)
 chyba kdekoli → RST=0 (pole okamžitě vypnuté), uvolni token, reset + boot (neblokující), backoff
```

SPI rámec: `NSS=0 → přenos → čekej BUSY=1 → NSS=1 → čekej BUSY=0` (datasheet PN5180, kap. 11.4).
Sběrnici zamyká ESPHome SPI delegát (`spi_device_acquire_bus`) jen po dobu jednoho rámce, takže
jiná SPI zařízení i ostatní čtečky mohou sběrnici používat, zatímco PN5180 příkaz zpracovává.

## Omezení

- Jen ISO14443A a ISO15693. **ISO14443B a FeliCa nejsou podporované** (ani v knihovně jef-sure).
- Víc karet najednou na jedné čtečce: hlásí se jedna (vždy stejná – deterministická antikolize).
- Telefony (Apple/Google Pay, HCE) mají náhodné UID – hodnota se mění, nelze je použít jako
  identifikátor; komponenta je jen nezahltí publikováním.
- MIFARE Classic/DESFire s náhodným UID (jsou nastavené tak) mají stejné omezení.
- Doba reakce: s výchozím `scan_interval: 200ms` ~0,2–0,4 s. Naměřeno: sken bez karty 35 ms
  (oba protokoly), s kartou ISO14443A 17 ms; nejdelší jednorázový běh `loop()` 3 ms bez karty,
  ~9 ms s kartou (antikolize běží synchronně, každý rámec < 1 ms).
- 7bajtová UID (NTAG/Ultralight) a ISO15693 jsou implementované a přeložené, ale zatím **nebyly
  ověřené s fyzickou kartou** (viz [TESTING.md](TESTING.md)).
- PN5180 s firmwarem < 3.x (velmi staré klony) nebyly testovány; komponenta odmítne čtečku, jejíž
  verze firmwaru vypadá nesmyslně (0x0000/0xFFFF).
- Karta s velkou anténou se u čteček těsně vedle sebe přečte na obou (dosah, ne chyba) – čtečky
  montuj aspoň ~10 cm od sebe.
- Antény blízko sebe se stále navzájem rozlaďují (kov, vzdálenost) – střídání polí řeší rušení,
  ne rozladění.

## Licence a původ

MIT. Protokolové sekvence (antikolize ISO14443A, inventory ISO15693, BUSY handshake, reset) vycházejí
z datasheetu NXP PN5180 a z MIT knihovny
[jef-sure/esp32-component-pn5180](https://github.com/jef-sure/esp32-component-pn5180).

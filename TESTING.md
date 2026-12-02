# Testovací plán a výsledky

Prostředí: Waveshare ESP32-S3-Nano (ESP32-S3 rev 0.2, 16 MB flash, 8 MB octal PSRAM), 3× PN5180
(product 4.0, firmware 4.0, EEPROM 153.0) na jedné SPI sběrnici podle zapojení v README,
ESPHome 2026.11.2, ESP-IDF 5.5.6, SPI 2 MHz. Testováno 2. 12. 2026 přes USB log
([examples/test-usb.yaml](examples/test-usb.yaml), logger DEBUG). Komponenta loguje každých 30 s
statistiku: počet skenů, průměrnou a maximální délku skenu, nejdelší jednorázový běh `loop()` a chyby.

| # | Test | Jak | Výsledek |
|---|---|---|---|
| 1 | Kompilace pro ESP32-S3-Nano | `esphome compile` testovací i produkční konfigurace (Wi-Fi, API, OTA) | ✅ bez chyb a bez warningů komponenty; RAM 16 %, flash 3,3 % (produkční: 31,9 % / 10,9 %) |
| 2 | Inicializace všech tří PN5180 | boot, RST → IDLE IRQ → čtení verzí z EEPROM | ✅ všechny tři „Reader ready“ hned po startu |
| 3 | UID na čtečce 1 | přiložení karty | ✅ `235CDB13`, `CE631505`, `F6FDA800` (ISO14443A), `on_tag` / `on_tag_removed` se spustily |
| 4 | UID na čtečce 2 | přiložení karty | ✅ `235CDB13`, `CE631505`, `F6FDA800`, `936F1B28` |
| 5 | UID na čtečce 3 | přiložení karty | ✅ `235CDB13`, `CE631505`, `F6FDA800`, `936F1B28` |
| 6 | Různé karty | 4 různé karty / klíčenky | ✅ ISO14443A se 4bajtovým UID. ⚠️ 7bajtové UID (NTAG/Ultralight) a ISO15693 **nebyly fyzicky testované** (karty nebyly k dispozici); kód je přítomný a přeložený |
| 7 | Přiložení a odebrání | karta přiložena a odebrána | ✅ UID publikováno do ~0,2 s, smazáno 1–2 s po odebrání (`clear_after: 1s`) |
| 8 | Karty u více čteček současně | `F6FDA800` na čtečce 2 + `235CDB13` na čtečce 3 po dobu ~5 s | ✅ obě UID publikována současně, každé jednou |
| 9 | Opakované skenování bez zahlcení | karta ležela 40+ s | ✅ jedno publikování, žádné opakování ani mazání; 149 skenů / 30 s na čtečku |
| 10 | Obnova po resetu čtečky | dočasný firmware [test-faults.yaml](examples/test-faults.yaml): `request_reset()` čtečky 2 každých 20 s + 4. „fantomová“ čtečka na nezapojených pinech | ✅ čtečka 2 je zpět online ve stejné sekundě, ostatní skenují dál (146–147 skenů / 30 s); nepřipojená čtečka se pozná při bootu, opakované pokusy s pauzou 0,5 → 30 s, varovný stav komponenty, ostatní čtečky neovlivněny. ⚠️ **Fyzické odpojení napájení čtečky nebylo provedeno** |

## Časování (naměřeno)

| Veličina | Hodnota |
|---|---|
| sken jedné čtečky bez karty (ISO14443A + ISO15693) | průměr 35 ms |
| sken s kartou ISO14443A (jen jeden protokol) | 17 ms |
| frekvence skenů na čtečku při `scan_interval: 200ms` | 146–149 / 30 s (≈ 5 Hz) |
| nejdelší jednorázový běh `loop()` bez karty | 3,1 ms (synchronní WUPA) |
| nejdelší jednorázový běh `loop()` s kartou | 8,3–9,6 ms (WUPA + antikolize + SELECT) |
| nejdelší `loop()` při bootu nepřipojené čtečky | 4,5 ms |
| chyby komunikace během ~15 min provozu | 0 |

Všechny hodnoty jsou pod hranicí 30 ms, od které ESPHome hlásí „took a long time for an operation“;
dlouhá čekání (LOAD_RF_CONFIG, RF_ON, ochranná doba pole, odpověď ISO15693, boot) jsou asynchronní.

## Pozorování

- Karta s velkou anténou (`CE631505`) se při čtečkách položených těsně vedle sebe občas přečetla na
  dvou čtečkách současně. Je to dosah antény, ne chyba: pole sousedních čteček nejsou nikdy zapnutá
  současně a každá čtečka má vlastní stav. Při montáži stačí čtečky od sebe oddálit (≥ 10 cm) nebo
  je oddělit kovem/feritem.
- Při prvních testech se karta „na čtečce 1“ hlásila jako `reader_3` – zkontroluj, že fyzické
  označení čteček odpovídá pinům v YAML.

## Co zbývá ověřit na hardwaru

1. Karta se 7bajtovým UID (NTAG21x / Ultralight / DESFire) – kaskádová úroveň 2.
2. ISO15693 štítek (ICODE SLIX apod.) – inventory a pořadí bajtů UID (`E0…`).
3. Fyzické odpojení a připojení napájení jedné čtečky za běhu (očekávané chování: varování
   „… failed, resetting the reader“, pokusy o reset s rostoucí pauzou, po připojení
   „Reader is back online“).
4. Provoz v Home Assistantu přes Wi-Fi/API (produkční YAML je přeložený, ale nebyl nahraný – chybí
   Wi-Fi údaje).

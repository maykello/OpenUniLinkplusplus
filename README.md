# Emulator zmieniarki CD Sony UniLink (ESP32-S3 + PCM5102A)

Sprzętowy i programowy emulator zmieniarki CD podłączany do magistrali Sony UniLink. Działa stabilnie i bez crashy na radiu **Sony CDX-M670**. Inne modele radioodtwarzaczy Sony z UniLink nie były testowane.

## Spis treści

1. [Co to robi](#co-to-robi)
2. [Sprzęt i schemat](#sprzęt-i-schemat)
   - [Złącze DB15 (J1)](#złącze-db15-j1)
   - [Zasilanie i samowyłączanie](#zasilanie-i-samowyłączanie)
   - [Konwerter poziomów i wejścia UniLink](#konwerter-poziomów-i-wejścia-unilink)
   - [ESP32-S3 i DAC PCM5102A](#esp32-s3-i-dac-pcm5102a)
   - [Tabela pinów ESP32-S3](#tabela-pinów-esp32-s3)
3. [Jak działa oprogramowanie](#jak-działa-oprogramowanie)
   - [Podział na rdzenie i zadania](#podział-na-rdzenie-i-zadania)
   - [Warstwa fizyczna i protokół UniLink](#warstwa-fizyczna-i-protokół-unilink)
   - [Wirtualna zmieniarka i sterowanie](#wirtualna-zmieniarka-i-sterowanie)
   - [CD-Text i komunikaty błędów na ekranie](#cd-text-i-komunikaty-błędów-na-ekranie)
   - [Zapis stanu i odcięcie zasilania](#zapis-stanu-i-odcięcie-zasilania)
4. [Przygotowanie pendrive'a](#przygotowanie-pendrivea)
5. [Diagnostyka i CrashLog](#diagnostyka-i-crashlog)
6. [Kompilacja i struktura repozytorium](#kompilacja-i-struktura-repozytorium)

## Co to robi

Emulator udaje przed radiem **dwie oryginalne zmieniarki płyt CD Sony** jednocześnie (grupa adresowa `0x30`, zazwyczaj przydzielane adresy `0x31` i `0x32` — na radiu widoczne kolejno jako **`CD2`** i **`CD3`** pod przyciskiem `MODE`, bez potrzeby stosowania fizycznego selektora źródeł `XA-C30`). Zamiast płyt odtwarza pliki audio z pendrive'a USB podpiętego do portu USB-OTG płytki **ESP32-S3 (N16R8)** i wysyła dźwięk przez I2S do przetwornika **PCM5102A**.

Podstawowe funkcje:
- Emulacja 2 niezależnych zmieniarek (`ZM1` -> `CD2`, `ZM2` -> `CD3`): łącznie do **28 płyt** (po 14 płyt na zmieniarkę: `ZM1CD01`..`ZM1CD14` oraz `ZM2CD01`..`ZM2CD14`), do 99 utworów na płytę, formaty `.mp3`, `.wav`, `.flac`, `.aac`.
- Sterowanie z panelu radia: przełączanie zmieniarek przyciskiem `MODE` (`18 10 F0 3X`), zmiana utworu (`0x26`/`0x27`), zmiana płyty (`0x28`/`0x29`), bezpośredni wybór płyty/utworu (`0xB0`), przewijanie w utworze FF/REW (`0x24`/`0x25` + `0x08 0x00`), tryby Repeat/Shuffle/Intro (`0x34`/`0x35`/`0x36`).
- Wysyłanie nazw płyt i utworów przez CD-Text (wariant 6-znakowy `0xD2`/`0xDA`/`0xD7` dla CDX-M670 oraz pola 8-znakowe `0xC9`/`0xD9` na żądanie).
- Niezależna pamięć w NVS dla każdej zmieniarki: ostatnia płyta, utwór, sekunda odtwarzania oraz przydzielony adres i maska arbitrażu.
- Automatyczne włączanie z linii `BUS_ON` radia i całkowite odcięcie zasilania po wyłączeniu radia.
- Obsługa hot-plug pendrive'a oraz wyświetlanie błędów sprzętowych i dyskowych na ekranie radia.

## Sprzęt i schemat

Schemat zaprojektowany jest w KiCad i znajduje się w katalogu [hardware/](hardware/):
- `Sony_Unilink_Emulator.kicad_sch` - schemat źródłowy KiCad
- `Sony_Unilink_Emulator.pdf` - eksport PDF
- `Sony_Unilink_Emulator.svg` - eksport SVG

![Pełny schemat ideowy emulatora Sony UniLink](hardware/schematic.png)

### Złącze DB15 (J1)

Do podłączenia do wiązki UniLink używane jest złącze DB15 (J1):

![Złącze magistrali DB15](hardware/img/schemat_zlacze_db15.png)

- Pin 1 (`12V_BAT`) - stałe +12 V z wiązki radia (przed bezpiecznikiem F1).
- Pin 2 (`BUS_ON`) - sygnał włączenia radia (+12 V = włączone, 0 V = wyłączone).
- Pin 4 (`CLOCK`) - zegar magistrali UniLink z radia (0-5 V).
- Pin 5 (`DATA`) - dwukierunkowa linia danych (aktywna stanem niskim, podciągana w radiu do 5 V).
- Pin 7 (`AUDIO_R_OUT`) - prawy kanał audio z PCM5102A.
- Pin 8 (`AUDIO_GND`) - masa audio.
- Pin 14 (`GND`) - wspólna masa zasilania i logiki.
- Pin 15 (`AUDIO_L_OUT`) - lewy kanał audio z PCM5102A.

### Zasilanie i samowyłączanie

![Układ zasilania i podtrzymania](hardware/img/schemat_zasilanie.png)

1. **Wejście 12 V:** bezpiecznik `F1` (0.75 A, na schemacie polimerowy PPTC 0.75 A 60 V, obudowa 0805) oraz jednokierunkowa dioda TVS `D1` (`SMBJ20A`).
2. **Klucz zasilania:** tranzystor P-MOSFET `Q1` (`P4407A`) między +12 V (za `F1`) a wejściem przetwornicy. Rezystor `R1` (10 kOhm) podciąga bramkę do źródła, więc w spoczynku `Q1` jest zamknięty.
3. **Załączanie i podtrzymanie:** N-MOSFET `Q2` (`PV606BA`) ściąga bramkę `Q1` do masy. Może go otworzyć:
   - sygnał `BUS_ON` przez diodę Schottky'ego `D3` (`BAT54`) przy włączeniu radia,
   - albo `ESP_POWER_LATCH` (`GPIO 9`) przez diodę `D4` (`BAT54`) po starcie ESP32-S3.
   Gdy radio znika (`BUS_ON` = 0 V), ESP32-S3 trzyma zasilanie na `GPIO 9` przez czas potrzebny na zapis danych, a potem ściąga `GPIO 9` do stanu niskiego i odcina zasilanie przetwornicy.
4. **Przetwornica 5 V (`U1`):** moduł step-down Mini-360 (MP2307DN) ustawiony na 5.0 V. Na wejściu kondensatory `C1` (100 nF) i `C2` (470 uF). Zasila ESP32-S3 (`5V_In`) i moduł PCM5102A (`VIN`).
5. **Zabezpieczenie wyjścia 5 V (crowbar):** tyrystor `Th1` (`2N6509G`), dioda Zenera `D5` (4.7 V), tranzystor `Q3` (`2N3904`), rezystory `R6` (1 kOhm), `R5` (4.7 kOhm) i kondensator `C5` (100 nF). Przy napięciu powyżej ok. 5.4-6.0 V tyrystor zwiera linię 5 V do masy i wyzwala bezpiecznik `F1`.

### Konwerter poziomów i wejścia UniLink

![Konwerter poziomów i wejścia UniLink](hardware/img/schemat_konwerter_poziomow.png)

Magistrala UniLink pracuje na poziomach 0-5 V, a ESP32-S3 na 3.3 V:
- **`BUS_ON` -> `ESP_BUS_ON` (`GPIO 4`):** rezystor `R11` (1 kOhm, 0.25 W), dioda Zenera `D6` (5.6 V) i dzielnik `R7`/`R8` (10 kOhm / 10 kOhm), co daje na pinie ESP32 ok. 2.8 V.
- **Konwerter poziomów `U4` (`TXB0102`):** `VCCA` zasilane z 3.3 V (z płytki ESP32-S3), `VCCB` z 5.0 V (z przetwornicy).
  - `CLOCK`: pin 4 DB15 -> `R9` (1 kOhm) + Zener `D7` (5.6 V) -> `B1` (`U4`), po stronie 3.3 V `A1` -> `GPIO 5`.
  - `DATA`: pin 5 DB15 -> `R12` (48 Ohm, 0.25 W) + Zener `D8` (5.6 V) -> `B2` (`U4`), po stronie 3.3 V `A2` -> `GPIO 6`.

### ESP32-S3 i DAC PCM5102A

![ESP32-S3 oraz przetwornik PCM5102A](hardware/img/schemat_esp32_dac.png)

- **ESP32-S3 (`U2`):** moduł ESP32-S3 N16R8 (16 MB Flash, 8 MB PSRAM), zasilany 5 V na pin `5V_In`. Pendrive podłączony do natywnego USB-OTG (`GPIO 19` D-, `GPIO 20` D+).
- **PCM5102A (`U3`):** zasilany z 5 V (`VIN`). Piny konfiguracyjne modułu podłączone do masy: `SCK` (wewnętrzny zegar z `BCK`), `FLT`, `DEMP`, `FMT` (standardowy I2S). Pin `XSMT` (Soft Mute) sterowany z `GPIO 16` (`LOW` = wyciszenie, `HIGH` = dźwięk). Wyjścia `AOUTL`, `AOUTR` i `AGND` idą na piny audio złącza DB15.

### Tabela pinów ESP32-S3

Zgodnie z `Config.h`, `AudioPlayer.h` i schematem:

| Pin ESP32-S3 | Nazwa w kodzie | Kierunek | Funkcja |
| :--- | :--- | :--- | :--- |
| GPIO 4 | `PIN_BUS_ON` | wejście | detekcja stanu `BUS_ON` (przez `R11`, `D6`, `R7`/`R8`) |
| GPIO 5 | `PIN_CLOCK` | wejście (ISR + PCNT + MCPWM) | zegar magistrali UniLink (przez `U4` A1) |
| GPIO 6 | `PIN_DATA` | dwukierunkowy | linia danych UniLink (przez `U4` A2) |
| GPIO 7 | `I2S_BCK_PIN` | wyjście | zegar bitowy I2S `BCK` do PCM5102A |
| GPIO 9 | `PIN_POWER_LATCH` | wyjście | podtrzymanie zasilania (dioda `D4` -> `Q2`) |
| GPIO 13 | `I2S_DIN_PIN` | wyjście | dane I2S `DIN` do PCM5102A |
| GPIO 15 | `I2S_LRCK_PIN` | wyjście | zegar kanałów I2S `LRCK` do PCM5102A |
| GPIO 16 | `I2S_XSMT_PIN` | wyjście | sprzętowe wyciszenie `XSMT` DAC PCM5102A |
| GPIO 19 | (USB D-) | dwukierunkowy | USB Host OTG D- (pendrive) |
| GPIO 20 | (USB D+) | dwukierunkowy | USB Host OTG D+ (pendrive) |
| GPIO 38 / 48 | `PIN_RGB_LED_B` / `PIN_RGB_LED_A` | wyjście | wbudowana dioda WS2812 na DevKitach, gaszona przy starcie |

## Jak działa oprogramowanie

Kod emulatora znajduje się w [ESP32/Emulator/src/](ESP32/Emulator/src/).

### Podział na rdzenie i zadania

Odbiór i nadawanie na magistrali UniLink są odizolowane od dekodowania audio, stosu USB i zapisów do pamięci Flash:

- **Przerwanie zegara `onClockEdge` (`UnilinkBus.cpp`, IRAM, priorytet 3):**
  - Wywoływane na zboczu narastającym `PIN_CLOCK` (czas bitu ~125 us).
  - Umieszczone w IRAM (`ESP_INTR_FLAG_IRAM`), dzięki czemu działa również podczas zapisów do Flash (NVS/LittleFS), gdy zwykłe zadania FreeRTOS są zatrzymane.
  - Zbiera bity do ramek 6-, 11- lub 16-bajtowych i przekazuje je do zadania protokołu przez statyczny bufor pierścieniowy (32 sloty) i powiadomienie `vTaskNotifyGiveFromISR`.
  - Obsługuje wieloslotową szybką ścieżkę (fast-path) bezpośrednio w przerwaniu dla obu wirtualnych zmieniarek: odpowiada na pingi (`01 12`) każdego przydzielonego adresu, na poll arbitrażu (`01 15`) składa maski gotowych zmieniarek operacją bitowego `OR` (`82 <maska>`, np. `0x04 | 0x08 = 0x0C`) oraz wysyła przygotowaną ramkę na grant (`01 13`) właściwej zmieniarki.
- **Zadanie `unilink` (Core 1, priorytet 20, stos 8192 B):**
  - Prowadzi sesję z radiem (`UnilinkProtocol.cpp`), buduje ramki (`UnilinkFramesTx.cpp`, `UnilinkDisplayText.cpp`), kolejkuje nadawanie i wykonuje Slave Break (`UnilinkScheduler.cpp`, `TxQueue.cpp`) oraz steruje logiką zmieniarki (`CdChanger.cpp`).
- **Zadanie `audio_dec` (Core 0, priorytet 2, stos 8192 B):**
  - Dekoduje pliki biblioteką `ESP32-audioI2S`, steruje wyciszeniem `XSMT` (odcisza 100 ms po starcie dekodowania, wycisza przy zmianie utworu i zatrzymaniu) i skanuje katalogi na pendrive (`MediaIndex.cpp`).
  - Przyjmuje polecenia z Core 1 wyłącznie przez flagi asynchroniczne, bez blokowania zadania `unilink`.
  - Przy starcie sprawdza, czy piny `BCK`, `LRCK`, `DIN` nie są zwarte do 3.3 V.
- **Zadania USB Host (Core 0, `UsbDrive.cpp`):**
  - `usb_lib` (prio 2), `usb_cli` (prio 3) i `usb_mnt` (prio 2) obsługują protokół USB Mass Storage BBB (SCSI `TEST UNIT READY`, `INQUIRY`, `READ CAPACITY`, `READ(10)`, `WRITE(10)`) i montują system plików pod VFS `/usb`.
- **Pętla główna `loop()` (Core 1, priorytet 1):**
  - Pilnuje stanu `BUS_ON` i sekwencji wyłączania (`powerOff()`), wywołuje `audioLoop()` (hot-plug i wykrywanie końca utworu), zapisuje stan NVS i ewentualny crash log w bezpiecznym oknie między pingami.

WiFi nie jest uruchamiane, a Bluetooth jest wyłączany przy starcie (`btStop()`).

### Warstwa fizyczna i protokół UniLink

Masterem magistrali jest radio - ono generuje zegar również podczas odpowiedzi zmieniarki. Po każdej ramce radio taktuje slot odpowiedzi (pusty slot czyta się jako `0x00`). Jeśli odpowiedź nie zostanie uzbrojona w oknie 4 ms (`BUS_RESPONSE_DEADLINE_US`), kod jej nie wysyła, żeby nie wejść w kolejną ramkę radia.

Zabezpieczenia warstwy fizycznej w `UnilinkBus.cpp`:
- **Filtr zakłóceń zegara:** 5 us przy odbiorze (`BUS_CLOCK_GLITCH_RX_US` - CDX-M670 potrafi taktować dwa sąsiednie bity bliżej niż 30 us), 30 us podczas nadawania i Slave Break (`BUS_CLOCK_GLITCH_US`), plus kontrola stanu wysokiego zegara po wejściu w ISR (`BUS_CLOCK_LEVEL_CHECK`).
- **Odzyskiwanie zgubionego bitu:** jeśli przy 6-bajtowej ramce do nas (ping `01 12`, grant `01 13`, poll `01 15`) ucieknie dokładnie 1 bit (odebrano 47 bitów i zaczyna się slot odpowiedzi), ISR dopasowuje wzorzec i mimo to wystawia poprawną odpowiedź.
- **Diagnostyka sprzętowa:** licznik impulsów `PCNT` na `GPIO 5` zlicza zbocza niezależnie od CPU (pozwala odróżnić zbocze zgubione przez ISR od braku zbocza na pinie), a `MCPWM0` capture mierzy opóźnienie wejścia w ISR w mikrosekundach.

Przebieg sesji:
1. **Discovery i przydział adresów:** na pierwsze rozgłoszenie `18 10 01 02` (ANYONE?) odpowiada `ZM1` ramką `10 30 8C ...`, dostaje `31 10 02 14` (adres `0x31`, maska `0x04`), potwierdza `10 31 8C ...` i wysyła rejestrację `30 31 70 A0` / `30 31 70 10`. Po zamknięciu przydziału (`18 10 01 04`) radio samo wysyła kolejne `18 10 01 02`, na które odpowiada `ZM2` i dostaje `32 10 02 18` (adres `0x32`, maska `0x08`), po czym rejestruje się analogicznie w `0x30`. Oba adresy i maski są zapisywane w NVS.
2. **Szybkie wznowienie z NVS:** po ponownym uruchomieniu emulator od razu nasłuchuje pingów i ramek `F0` na obu zapamiętanych adresach (`0x31` i `0x32`), dzięki czemu radio wchodzi bezpośrednio na ostatnio używaną zmieniarkę bez ponownego discovery.
3. **Dołączanie w trakcie pracy (Late Join):** jeśli brakuje przydzielonego adresu i przychodzi `18 10 01 11`, emulator wysyła ramkę `10 18 04 00`, po czym radio wykonuje ponowne discovery.
4. **Pingi:** radio i procesor ekranu (`0x14`) cyklicznie wysyłają `3X 10/14 01 12` do każdej ze zmieniarek (co ok. 3.1 s per zmieniarka). Przerwanie odpowiada od razu bajtem statusu mechanizmu danej jednostki.
5. **Slave Break i arbitraż:** gdy którakolwiek ze zmieniarek ma ramkę do wysłania (czas `0x90`, status `0xC0`, CD-Text, mapę magazynka `0x95`, info płyty `0x97`, DiscID `0xC5`/`0xD5`), czeka na bezczynną falę na linii `DATA` (~8 ms stan dominujący / ~8 ms recesywny), po 2 ms fazy recesywnej ściąga `DATA` na 3 ms. Radio wysyła `18 10 01 15`, ISR odpowiada ramką `82 <maska>` (suma bitowa `OR` masek gotowych jednostek), radio daje grant `3X 10/14 01 13`, a ISR nadaje przygotowaną ramkę danej jednostki. Jeśli w trakcie impulsu Break radio ruszy z zegarem, ISR natychmiast zwalnia linię `DATA`.
6. **Priorytety nadawania (`TxQueue`):** każda wirtualna zmieniarka ma własną statyczną kolejkę 16-elementową (bez alokacji ze sterty). Najpierw idą ramki protokołowe (status/rejestracja, `0x9C`, DiscID `0xC5`/`0xD5`, magazynek `0x95`/`0x97`, ikony `0x94`), potem ramka ekranu (`0xC0` / `0x90` / `0x8E`), a między tickami czasu segmenty CD-Text.

### Wirtualna zmieniarka i sterowanie

Moduł `CdChanger` utrzymuje stan odtwarzania i maszynę stanów mechanizmu (`UnilinkFrame::MechState`):
- `Init` (`0x80`) -> po 800 ms od pierwszego pingu przechodzi w `Idle` (`0x80`), albo od razu startuje odtwarzanie, jeśli radio już wybrało zmieniarkę jako źródło i indeks USB jest gotowy.
- `LoadingTrack` (`0x40`, 80 ms) -> używane przy zmianie płyty, przechodzi w `ChangedCd`.
- `ChangedCd` (`0x20`, 250 ms) -> wyszukiwanie utworu, radio wyświetla czas `--:--`. Stany przejściowe kończą się dopiero po odczytaniu przez radio (lub po bezpiecznym limicie 500 ms) i po gotowości indeksu USB.
- `Playing` (`0x00`) -> odtwarzanie, czas liczony monotonicznie z `millis()` i wysyłany co sekundę ramką `0x90`.
- `Seeking` (bajt statusu raportowany jako `0x00`, bo na `0x21` CDX-M670 chowa zegar i pokazuje `--:--`).

Obsługa przycisków i trybów:
- **Poprzedni utwór (`0x27`):** powyżej 2. sekundy restartuje bieżący utwór; przy czasie <= 2 s cofa na poprzedni utwór (albo na ostatni utwór poprzedniej niepustej płyty).
- **Następny utwór (`0x26`):** przechodzi na kolejny utwór, a po ostatnim na pierwszy utwór następnej niepustej płyty.
- **Zmiana płyty (`0x28`/`0x29`):** przeskakuje bezpośrednio na kolejną/poprzednią niepustą płytę.
- **Przewijanie FF/REW (`0x24`/`0x25`, puszczenie `18 10 08 00`):** od razu przesuwa licznik o 1 s, potem przyspiesza w trzech progach:
  - 0-2 s trzymania: x3,
  - 2-7 s trzymania: x8,
  - powyżej 7 s: x16.
  Co 300 ms (`SEEK_AUDIO_MS`) dekoder przeskakuje do nowej pozycji przy głośności obniżonej o 5 stopni (z 21), więc w głośnikach słychać przewijany materiał. Po dojechaniu do końca utworu przy FF przechodzi na następny utwór. Limit bezpieczeństwa bez ramki `08 00` to 30 s.
- **Repeat / Shuffle / Intro (`0x34`/`0x35`/`0x36`):** przełączają flagi i wysyłają ramkę ikon `0x94`. Auto-przejście po końcu utworu uwzględnia `Repeat`:
  - `Off` - gra kolejne utwory i niepuste płyty, zatrzymuje się po ostatnim utworze ostatniej płyty,
  - `One` - powtarza bieżący utwór,
  - `All` - zapętla całą listę płyt.
- **Przełączenie źródła / zmieniarki / wyłączenie radia:** ramka `18 10 F0 3X` przełącza aktywną wirtualną zmieniarkę (usypia poprzednią z zapamiętaniem jej płyty/utworu/sekundy i wznawia wybraną na wspólnym dekoderze `AudioPlayer`), natomiast `F0` na inne źródło lub `0x87` (radio off) zatrzymuje audio (`CdChanger::sleep()`).

### CD-Text i komunikaty błędów na ekranie

Nazwy trafiające na wyświetlacz przechodzą przez `CdText::sanitizeAscii()`:
- Dla utworu: obcinane jest rozszerzenie pliku (`.mp3`, `.wav`, `.flac`, `.aac` itp.) oraz początkowy prefiks numeryczny (np. `01 - Comfortably Numb.mp3` -> `Comfortably Numb`).
- Dla płyty: tekst po kropce z nazwy folderu (np. `ZM1CD02.Pink Floyd` -> `Pink Floyd`; jeśli folder nazywa się samo `ZM1CD02`, wyświetla się `ZM1CD02`).
- Polskie znaki UTF-8 (`ą ć ę ł ń ó ś ź ż`) są zamieniane na ASCII, znaki `_` na spacje, wielokrotne spacje są redukowane, a pozostałe znaki spoza ASCII `0x20..0x7E` są usuwane.

Dla CDX-M670 tekst wysyłany jest w ramkach 6-znakowych (`0xD2` dla utworu, `0xDA` dla płyty, maksymalnie 12 znaków na nazwę - dwie ramki po 6 znaków, zakończone znacznikiem `0xD7`) w 3-etapowej sekwencji flag przy numerze płyty (`0x8 -> 0xB -> 0xA`) zgodnej ze sniffem oryginalnej zmieniarki. Na zapytania `0x84 0xD9` obsługiwany jest także klasyczny wariant 8-znakowy (`0xC9`/`0xD9`, `0xCD`/`0xDD`).

Uwaga do trybów `Repeat::One` i `Repeat::All`: w aktualnym kodzie (`UnilinkDisplayText.cpp`) włączenie Repeat przełącza tekst na tymczasowy podgląd testowy `OBD` (nazwa płyty `OBD`, symulowane wartości `mBar` / `mg` odświeżane co 1 s). W trybie normalnym (`Repeat::Off`) wyświetlane są nazwy folderów i plików.

**Komunikaty błędów na ekranie radia (`Diagnostics`):**
Jeśli wystąpi błąd, emulator przechodzi w tryb wyświetlania błędu (nazwa płyty `ERROR`, czas kręci się w zakresie `99:01`..`99:10`), a jako tytuł utworu wysyła komunikat:
- `PIN X VCC` - zwarcie linii I2S (BCK/LRCK/DIN) do 3.3 V
- `DAC FAIL` - błąd konfiguracji pinów I2S
- `I2S TASK` - błąd alokacji pamięci/zadania audio
- `USB FAIL` - błąd inicjalizacji stosu USB Host
- `NO PENDRIVE` - brak podłączonego pendrive'a (po 8 s od startu)
- `FAT32 ERR` - pendrive podłączony, ale nie udało się zamontować FAT32
- `NO TRACKS` - brak plików audio w folderach `ZM1CD01`..`ZM2CD14`
- `EMPTY CD` - wybrana płyta jest pusta
- `BAD FILE` - błąd otwarcia lub dekodowania pliku

### Zapis stanu i odcięcie zasilania

Zapisy do Flash (NVS i LittleFS) zatrzymują na chwilę kod na CPU, dlatego są wykonywane wyłącznie:
- w bezpiecznym oknie `flashWriteWindow()` - 60..400 ms po odpowiedzi na ping (już po pingu radia i po pingu procesora ekranu `31 14 01 12`) oraz min. 3 s po przydziale adresu,
- albo gdy magistrala jest nieaktywna (`BUS_ON = 0`).

Podczas gry bieżąca płyta, utwór i sekunda zapisują się do NVS przy każdej zmianie utworu oraz okresowo co 30 s.

Procedura po wyłączeniu radia (`BUS_ON` opada do 0 V, debounce 12 ms):
1. Przez pierwsze 500 ms audio nie jest jeszcze zatrzymywane - CDX-M670 potrafi ściągnąć `BUS_ON` na ~220 ms w trakcie własnego discovery.
2. Po 500 ms (`BUS_OFF_AUDIO_STOP_MS`) zatrzymywane jest audio i zapamiętywana bieżąca sekunda.
3. Po 600 ms (`CRASHLOG_DUMP_AFTER_BUS_OFF_MS`) zrzucany jest ewentualny oczekujący CrashLog na pendrive oraz zapisywany indeks płyt do LittleFS (jeśli był nieaktualny).
4. Po 2000 ms (`BUS_OFF_SUICIDE_DELAY_MS`) `powerOff()` wymusza zapis NVS (`CdChanger::persistNow()`, `UnilinkProtocol::persistNow()`), dopisuje zaległy CrashLog/indeks, czeka 100 ms, sprawdza jeszcze raz czy `BUS_ON` nie wrócił i ustawia `GPIO 9` (`PIN_POWER_LATCH`) w stan `LOW`, odcinając zasilanie przetwornicy.

## Przygotowanie pendrive'a

Pendrive musi mieć system plików **FAT32**. `UsbDrive.cpp` obsługuje tablicę partycji MBR, GPT oraz format bez tablicy partycji (super-floppy). Do sformatowania pendrive'a na Windows (MBR + FAT32) można użyć skryptu [ESP32/format_pendrive.py](ESP32/format_pendrive.py).

Struktura katalogów:

```text
PENDRIVE/
├── ZM1CD01/
│   ├── 01 - Pierwszy utwor.mp3
│   ├── 02 - Drugi utwor.flac
│   └── 03 - Trzeci utwor.wav
├── ZM1CD02.Pink Floyd/
│   ├── 01. Time.mp3
│   └── 02. Money.mp3
...
├── ZM1CD14.Ostatnia plyta ZM1/
│   └── Utwor.aac
├── ZM2CD01.Mike Oldfield/
│   └── 01. Moonlight Shadow.mp3
...
└── ZM2CD14.Ostatnia plyta ZM2/
    └── Utwor.mp3
```

Zasady nazewnictwa:
- Katalogi muszą nazywać się `ZM1CD01`..`ZM1CD14` (pierwsza zmieniarka, `CD2` na radiu) oraz `ZM2CD01`..`ZM2CD14` (druga zmieniarka, `CD3` na radiu), opcjonalnie z etykietą po kropce, np. `ZM2CD01.Rock` (wielkość liter `ZM`/`CD` nie ma znaczenia; akceptowany jest też wariant `ZM01CD01`).
- Po numerze płyty dopuszczalna jest wyłącznie kropka (np. folder `ZM1CD01backup` zostanie zignorowany).
- Obsługiwane rozszerzenia plików: `.mp3`, `.wav`, `.flac`, `.aac`.
- Pliki w katalogu są sortowane alfabetycznie (bez rozróżniania wielkości liter) do limitu 99 plików na folder.
- Indeks płyt i utworów dla obu zmieniarek jest trzymany w pamięci PSRAM (podwójny bufor, ~766 KB) oraz cachowany w wewnętrznej pamięci Flash ESP32 (LittleFS, plik `/unilink_index.dat`, format `UNILINK_INDEX_V4`). Przy kolejnym starcie emulator sprawdza liczbę wolnych klastrów FAT32 pendrive'a - jeśli się zgadza, wczytuje gotowy indeks z LittleFS zamiast skanować katalogi od zera.

## Diagnostyka i CrashLog

Podsystem diagnostyczny realizują pliki `Logger.cpp` i `Diagnostics.cpp` (całkowicie offline, bez WiFi i BT):
- **UART (921600 baud):** bufor TX 8 KB, własny `printf` bez alokacji na stercie (żeby nie blokować przerwań) oraz linia `[STAT]` co 2 s (liczba ramek, pingów, grantów, breaków, błędów, zakłóceń, statystyki PCNT i maksymalne opóźnienie ISR z MCPWM).
- **Czarna skrzynka w RAM (`.noinit`):**
  - Bufor kołowy 128 ostatnich ramek i zdarzeń magistrali (`RX`, `TX`, `FIX`, `CUT`, `BAD`, `EDGE`, `SLOW`, `BREAK`, `RESET`, `FLASH`/`FLEND`, `BUSON`/`BUSOF`) ze znacznikami czasu w milisekundach.
  - Bufor kołowy ostatnich 8 KB logów tekstowych.
  - Oba bufory leżą w sekcji `.noinit`, więc przeżywają restart po `PANIC`, `WDT` lub `BROWNOUT` i po restarcie trafiają do migawki.
- **Zrzut plików na pendrive:** w razie wykrycia zdarzenia (reset ESP32, nieoczekiwany reset magistrali `18 10 01 00`, zanik `BUS_ON` bez ramki `87 OFF`, cisza radia > 5 s przy `BUS_ON = 1`) zamrażana jest migawka w RAM, a następnie zapisywana na pendrive w katalogu `/CrashLogs/crash_00001.txt`, `crash_00002.txt` itd. Zrzut wykonywany jest w bezpiecznym oknie między pingami albo po wyłączeniu radia. Rotacja pilnuje maksymalnie 10 plików (`CRASHLOG_MAX_FILES = 10`).

## Kompilacja i struktura repozytorium

Projekt budowany jest w **PlatformIO** (konfiguracja w [ESP32/Emulator/platformio.ini](ESP32/Emulator/platformio.ini)):
- płytka: `4d_systems_esp32s3_gen4_r8n16` (ESP32-S3, 240 MHz, 16 MB Flash QIO, PSRAM, partycje `huge_app.csv`)
- framework: Arduino (rdzeń Arduino na Core 1, USB CDC/MSC/DFU wyłączone, bo port USB-OTG pracuje jako USB Host)
- zależność: `esphome/ESP32-audioI2S@^2.3.0`
- prędkość monitora szeregowego: `921600`

Zawartość repozytorium:
- `ESP32/Emulator/` - główny projekt PlatformIO emulatora
- `ESP32/Sniffer_dlaESP32/` - pasywny sniffer magistrali Sony UniLink na ESP32-S3 (piny 4, 5, 6)
- `ESP32/format_pendrive.py` - pomocniczy skrypt Windows (diskpart) do formatowania pendrive'a jako MBR + FAT32
- `hardware/` - schemat KiCad, PDF, SVG i zrzuty bloków schematu
- `Python logger/` - skrypty Pythona do zbierania i analizy logów z portu szeregowego
- `piny kabla unilink.txt` - notatki z rozpiską kolorów i pinów kabli UniLink

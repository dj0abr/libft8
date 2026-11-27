# libft8 in C++ integrieren

`libft8` ist eine C++20-Bibliothek für FT4 und FT8 unter Linux. `encode()` und `decode()` verarbeiten einzelne Nachrichten oder Empfangsslots. `Transceiver` ergänzt Slotplanung, PTT-Aufträge und den automatischen QSO-Ablauf. Die Anwendung bindet das Funkgerät an.

## Installation und CMake

Das Projekt liegt in `/Daten/funk/ft8/libft8`. Bei Bedarf installiert `./prepare.sh` die Build-Abhängigkeiten. `./build_ft8.sh` erzeugt die Installation unter `build/install/`. Darin liegen `lib/libft8.so`, `include/libft8/libft8.hpp` und das CMake-Paket. Qt wird für das Test-GUI gebraucht. C++-Anwendungen müssen für Version 0.2 neu gebaut werden.

```cmake
cmake_minimum_required(VERSION 3.20)
project(mein_programm LANGUAGES CXX)

find_package(libft8 CONFIG REQUIRED)
add_executable(mein_programm main.cpp)
target_link_libraries(mein_programm PRIVATE libft8::libft8)
```

```bash
cmake -S . -B build -Dlibft8_ROOT=/Daten/funk/ft8/libft8/build/install
cmake --build build
./build/mein_programm
```

Die folgende `main.cpp` erzeugt FT8-Sendeaudio für einen CQ-Ruf bei 1 500 Hz Audiooffset. `frame.samples` enthält die PCM-Daten.

```cpp
#include <libft8/libft8.hpp>
#include <iostream>

int main()
{
    const auto frame = ft8::encode(ft8::Mode::FT8, "CQ K1ABC FN42", 1500);
    std::cout << frame.message.text << " · " << frame.samples.size() << " Samples\n";
}
```

## Audio und Konfiguration

| Wert | Format |
| --- | --- |
| RX- und TX-Audio | 12 000 Samples/s, mono, PCM16 als vorzeichenbehaftete `std::int16_t`-Werte im Speicher. Der Adapter passt die Soundkartenrate in beide Richtungen an. |
| Live-RX | `submit_audio(ft8::sample_index(adc_utc), samples)`. `adc_utc` ist die UTC-Aufnahmezeit des ersten Samples. Blöcke enthalten 1 bis 12 000 Samples. Der Sampleindex läuft über Slots und Datenlücken hinweg weiter. |
| Offline-RX | `decode(mode, samples, options, slot_utc)`. Der Block beginnt an der UTC-Slotgrenze. Ein Slot umfasst 90 000 Samples bei FT4 oder 180 000 bei FT8. Kürzere Blöcke werden mit Nullen ergänzt. |
| Konfiguration | `ft8::Transceiver radio(ft8::Config::load("config.json"));` startet im Empfang. In der JSON-Datei sind `callsign` und `locator` Pflicht. `mode`, RX-Suchbereich, TX-Audiooffset und PTT-Zeiten sind optional. [JSON-Beispiel](config.example.json) |

UTC-Zeiten sind `ft8::Time` (`std::chrono::system_clock::time_point`). `sample_index()` und `sample_time()` rechnen zwischen UTC und Samples seit der Unix-Epoche um. Für den laufenden Betrieb braucht der Rechner synchronisierte UTC.

## Kommandos und Ereignisse

| Aufruf | Verwendung |
| --- | --- |
| `command(Command{Type::ArmTx})` | TX freigeben. `DisarmTx` sperrt TX und bricht ein laufendes QSO ab. `Type` steht für `ft8::Command::Type`. |
| `CallCQ`, `StartQso`, `Abort` | CQ rufen, eine Station anrufen oder das QSO abbrechen. `StartQso` übernimmt `peer` oder einen aktuellen `Decode` in `selected`. |
| `SetAuto` | Über `automatic` zwischen `Off`, `CallCQ` und `AnswerCQ` wählen. `AnswerCQ` beantwortet CQ-Rufe und direkte Anrufe an das eigene Rufzeichen. |
| `SetMode`, `SetTxFrequency` | Über `mode` oder `tx_hz` den Modus oder TX-Audiooffset ändern. Ein Moduswechsel beendet das laufende QSO. Den Offset zwischen QSOs ändern. |
| `SetDialFrequency` | Über `dial_frequency_hz` die tatsächliche HF-Dial-Frequenz in Hz für das nächste QSO angeben. Der Wert `0` steht für unbekannt. |
| `set_ignore_qso_replies(bool)` | Timeout-Test schalten. Die RX-Ereignisse bleiben sichtbar. |
| `take_events()` | Liefert RX, TX, Statuswechsel, QSO-Abschluss und Fehler. Bei `Finished` enthält `outcome` das Ergebnis, etwa `Timeout`. `CommandRejected`, `SlotMissed` und `Radio` liefern Hinweise in `detail`. |

`command()` bestätigt mit `true` die Aufnahme in die Warteschlange. Die Anwendung liest das Ergebnis über die Ereignisse.

| Daten | Felder |
| --- | --- |
| `Event` bei RX/TX | `utc` ist die UTC-Slotzeit. `mode` und `frequency_hz` geben Modus und Audiooffset in Hz an. RX steht in `rx`, TX in `tx`. Bei TX enthält `audio_start` den vom Adapter gemeldeten Start. |
| `Decode` | `message`, `snr_db` und `dt_seconds` (Zeitabweichung in Sekunden). `sync`, `quality`, `ap` und `pass` dienen der Decoderdiagnose. |
| `Message` | `text` ist der Nachrichtentext. `source` und `destination` enthalten Rufzeichen oder als Ziel `CQ`. `kind` kennzeichnet die Nachricht, `value` enthält zum Beispiel den Locator oder Rapport. Ein unbekannter Hash erscheint im Text als `<...>`, das zugehörige Rufzeichenfeld bleibt leer. |

## Freitext senden

```cpp
radio.command(ft8::Command{ft8::Command::Type::ArmTx});
radio.send_free_text("TNX 73");
```

Bei freigegebenem TX und freiem Sender plant `send_free_text()` eine
einmalige Aussendung im nächsten verfügbaren Slot. Der FT4-/FT8-Freitext
(Typ 0.0) fasst bis zu 13 Zeichen aus `A–Z`, `0–9`, Leerzeichen und
`+ - . / ?`. Kleinbuchstaben werden groß geschrieben. Leerzeichen am
Rand entfallen, Leerzeichen innerhalb der Nachricht bleiben erhalten.
[FT4- und FT8-Protokoll](https://wsjt.sourceforge.io/FT4_FT8_QEX.pdf)

`true` bestätigt die Aufnahme in die Befehlswarteschlange. Ein laufendes
QSO, eine bereits geplante Sendung oder ungültiger Text führen zu
`CommandRejected`. Das Ergebnis einer geplanten Freitextsendung steht
in `FreeTextFinished.outcome`. Das Funkgerät bearbeitet PTT und Audio
wie bei jeder anderen Sendung. `Abort` bricht den Auftrag ab.

## Sendeaufträge und PTT

Der Funkgeräteadapter leert `take_radio_actions()` alle paar Millisekunden. Audio und PTT werden über C++-Datenstrukturen im selben Prozess übergeben.

1. Bei `Transmit` PTT setzen und `tx.frame->samples` ab `tx.audio_start` abspielen. Der späteste Start steht in `tx.latest_audio_start`. `tx.audio_end` ist das Ende der Wellenform. Bei einem späten Start liefert `playback_offset(tx, erste_dac_zeit)` die Zahl der zu überspringenden Samples. Ein leeres Ergebnis bedeutet, dass der Start außerhalb des Sendefensters liegt.
2. Mit `report_radio()` und derselben `tx.id` zunächst `Started` samt geschätzter oder gemessener UTC-Zeit des ersten abgespielten Samples melden. Nach der Wiedergabe und Freigabe der PTT folgt `Completed`. Bei Fehlern oder abgelaufenem Sendefenster `Failed` mit `detail` melden.
3. Bei `Cancel` das Audio für die zugehörige ID stoppen, gepufferte Samples verwerfen und PTT freigeben. Der Adapter überwacht `tx.ptt_deadline` selbst und gibt PTT spätestens dann frei.

## ADIF und QRZ Logbuch

```json
{
  "callsign": "K1ABC",
  "locator": "FN42",
  "adif_log_path": "libft8.adi",
  "dial_frequency_hz": 14074000,
  "qrz_api_key": ""
}
```

Jedes abgeschlossene QSO erhält einen ADIF-Eintrag mit UTC, Rufzeichen, Modus,
verfügbaren Rapporten und Locator. FT8 wird als `MODE=FT8` gespeichert. Für
FT4 verwendet ADIF `MODE=MFSK` und `SUBMODE=FT4`. Aus der Dial-Frequenz übernimmt libft8
`FREQ` in MHz und ermittelt `BAND`. Für einen vollständigen Logbuchimport die
tatsächliche Dial-Frequenz im JSON, im GUI oder mit `SetDialFrequency` setzen.
Standardmäßig liegt `libft8.adi` neben der JSON-Datei. `Config::load()` löst
relative Logpfade von dort aus auf. Beim direkten Aufbau von `Config`
gilt das Arbeitsverzeichnis. [ADIF-Spezifikation](https://adif.org/318/ADIF_318.htm)

`AutoMode::AnswerCQ` überspringt bei CQ-Rufen vollständige Rufzeichen, mit
denen im selben Log in den letzten **72 Stunden** ein QSO abgeschlossen wurde.
Der Filter gilt band- und modusübergreifend. Beim Start liest libft8 vorhandene
ADIF-Einträge. Die Automatik beantwortet direkte Anrufe an das eigene Rufzeichen
auch innerhalb der 72 Stunden. Bei mehreren Rufen nimmt sie den ersten
geeigneten. `StartQso` bleibt für gezielte Anrufe verfügbar.

Mit einem QRZ-Logbuchschlüssel in `qrz_api_key` und einer Dial-Frequenz in einem
ADIF-Band lädt libft8 den Eintrag nach dem lokalen Speichern per HTTPS hoch.
QRZ verlangt für den API-Upload ein passendes Abonnement. Bei einem
fehlgeschlagenen Upload bleibt der Eintrag im ADIF-Log und kann importiert werden.
[QRZ Logbook API](https://www.qrz.com/docs/logbook/QRZLogbookAPI.html)

`take_events()` meldet `LogSaved`, `LogError`, `QrzUploaded` oder `QrzError`
mit Rufzeichen in `peer` und Ergebnis in `detail`. `Finished` meldet den QSO-Abschluss.

## Threads und Beenden

- Mehrere Threads dürfen RX-Blöcke, Kommandos und Funkgeräteberichte einreichen. `submit_audio()` kopiert die Samples. Die Eingänge verwenden begrenzte Warteschlangen und melden Ablehnung mit `false`. Rufe sie aus einem Worker auf, wenn dein Audio-Callback blockierungsfrei bleiben muss.
- Pro Warteschlange liest genau ein Verbraucher. `take_events()` und `take_radio_actions()` entnehmen die Daten aus ihren jeweiligen Warteschlangen.
- Der WSJT-X-Empfangszustand wird pro Prozess geteilt. Verwende für unabhängige parallele Empfänger getrennte Prozesse. Plane Offline-`decode()` außerhalb des Live-Empfangs, da beide denselben Decoder belegen.
- ADIF und QRZ werden im Hintergrund verarbeitet. `radio.stop()` beendet die Slotplanung. Anschließend `Cancel` abholen und den Funkgeräteadapter abbauen. Beim Zerstören des `Transceiver` laufen ausstehende Logbuchaufträge zu Ende.

[API-Header](include/libft8/libft8.hpp) · [Audio und PTT im Qt-Beispiel](examples/soundcard.cpp) · [GPLv3](COPYING)

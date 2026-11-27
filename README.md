# libft8

C++20-Bibliothek für FT4 und FT8 unter Linux. Sie verarbeitet UTC-synchrones
Mono-Audio mit 12 000 Samples/s, dekodiert und kodiert WSJT-X-kompatible
Nachrichten und steuert Standard-QSOs in beiden Rollen. Das Qt-Testprogramm
bindet eine Soundkarte und bei Bedarf eine serielle PTT an.

## Build und Start

```bash
cd /Daten/funk/ft8/libft8
./prepare.sh
./build_ft8.sh
./build.sh
cp -n config.example.json config.json
```

`prepare.sh` installiert die Debian-/Ubuntu-Pakete per apt und benötigt
Administratorrechte. Der Build verwendet die mitgelieferten Quellen und
benötigt keinen WSJT-X-Download. `build_ft8.sh` baut die Bibliothek, führt
die Tests aus und installiert Header, Bibliothek und CMake-Paket nach
`build/install/`. `build.sh` baut zusätzlich die Beispiele gegen dieses
installierte Paket und prüft sie. `LIBFT8_BUILD_ROOT` erlaubt einen anderen
Build-Pfad.

In `config.json` das eigene Rufzeichen und den eigenen Maidenhead-Locator
eintragen. Die Werte in `config.example.json` dienen nur den Beispielen.

```bash
./build/examples/ft8-example
./build/examples/ft8-test-gui config.json
```

Im GUI den Audio-Eingang und -Ausgang wählen und **Audio starten** drücken.
Der Eingang wird bei verfügbarer Unterstützung mit 48 kHz geöffnet. Der
Adapter rechnet das Signal mit Antialiasing auf 12 kHz Mono um und konvertiert
das Sendeaudio zur Rate des Ausgabegeräts. Die Tabelle zeigt UTC-Slotzeit,
Richtung, SNR, Zeitdifferenz, Audiooffset, Rufe und Nachrichtentyp. SNR und
DT sind Empfangsmesswerte.

Mit leerem Feld **Serielle PTT** spielt das Programm Sendeaudio ab und
simuliert PTT. Für eine passende serielle PTT-Schaltung den Gerätepfad
(z. B. `/dev/ttyUSB0`) und RTS oder DTR wählen. Das GUI schaltet die Leitung
über Linux-ioctl und begrenzt die PTT-Dauer mit einer eigenen monotonen Uhr.
Mit **TX freigeben** wird die Zeile **Automatik** bedienbar. **CQ- und
Direktanrufe beantworten** wählt den ersten geeigneten CQ-Ruf oder direkten
Anruf an das eigene Rufzeichen und führt mit dieser Station das QSO. **Selbst CQ
rufen** aktiviert den automatischen CQ-Ruf. Ein Doppelklick auf einen
aktuellen Decode übernimmt Rufzeichen und Slot für ein manuelles QSO.
**QSO abbrechen** beendet Audio und PTT und schaltet die Automatik aus.

Für einen Timeout-Test **Antworten der Gegenstation verwerfen** aktivieren
und ein QSO starten. Empfangene Antworten bleiben in der RX-Tabelle
sichtbar. Die QSO-Steuerung behandelt sie wie ausgebliebene Antworten.
Die Checkbox ist beim Programmstart aus.

Für präzises Slot-Timing braucht der Rechner synchronisierte UTC. Qt und
das Audiogerät puffern Daten. Die getrennten RX-/TX-Latenzwerte im GUI werden
für Zeitstempel und Wiedergabe verwendet und starten bei jeweils 30 ms.
Sie müssen für Funkbetrieb zur tatsächlich verwendeten Audiokette passen.
Der im GUI angezeigte Startzeitpunkt ist eine Schätzung aus der Latenz.
Bei aktivierter serieller PTT muss das Funkgerät einen zur Schnittstelle
passenden PTT-Eingang haben.

Im Feld **Freitext** kann bei freigegebenem TX eine Nachricht für den nächsten
Sendeslot eingereiht werden. Erlaubt sind bis zu 13 Zeichen aus `A–Z`,
`0–9`, Leerzeichen und `+ - . / ?`. **Einmal senden** plant genau eine
Aussendung. Während eines laufenden QSOs ist diese Funktion gesperrt.
[Freitext über die C++-API](INTEGRATION.md#freitext-senden)

## Einbindung in ein C++-Projekt

Der [Integrationsleitfaden](INTEGRATION.md) enthält das CMake-Beispiel, die
Audio- und Ereignisformate sowie die Schnittstellen für Funkgerät und GUI.

## Zeitverhalten und QSO

FT8 verarbeitet die vorhandenen Samples in Stufen bei 11,808, 13,536 und
14,400 Sekunden. Bei `decode_depth: 1` nutzt WSJT-X nur den letzten Lauf. FT4 startet bei 6,048 Sekunden. Treffer werden während
des Decoderlaufs verarbeitet. Der Sender hat einen getrennten WSJT-X-Zustand,
damit die Antwort parallel zur restlichen Dekodierung vorbereitet werden
kann. Bei zu spätem Start meldet die Bibliothek den verpassten Slot.
Die konfigurierbare Verspätung ist standardmäßig auf 180 ms für FT8 und
100 ms für FT4 begrenzt. Diese Werte sind Ausgangswerte für Messungen an
der jeweils verwendeten Audiokette.

Der Standard-QSO-Automat sendet Initialversuch plus bis zu drei
Wiederholungen, zählt nur vom Adapter bestätigte Sendungen und beendet
den Einzelversuch nach dem anschließenden erfolglosen Empfangsslot.
Die Automatik kann anschließend ein neues QSO beginnen. Die Bibliothek
verarbeitet jeweils ein QSO pro Funkgerät. Umfang des Automaten ist der
Standard-Austausch; Contest- und Fox/Hound-Nachrichten bleiben außerhalb
der QSO-Steuerung.

## Logbuch

Abgeschlossene QSOs werden in `libft8.adi` neben der Konfigurationsdatei
gespeichert. Beim automatischen Beantworten von CQ überspringt libft8
Stationen, mit denen in den letzten 72 Stunden ein QSO abgeschlossen wurde.
Für einen vollständigen Logeintrag die tatsächliche **Dial-Frequenz (MHz)**
im GUI oder `dial_frequency_hz` in der Konfiguration setzen. Mit einem
QRZ-Logbuchschlüssel in `qrz_api_key` wird der Eintrag zusätzlich hochgeladen.
[Logbuch-Einstellungen und Ereignisse](INTEGRATION.md#adif-und-qrz-logbuch)

## Sonderrufzeichen

Für Sonderrufzeichen wie `YW18FIFA` und zusammengesetzte Rufzeichen wie
`PJ4/K1ABC` verwendet FT4/FT8 die 77-Bit-Nachrichtenformate von WSJT-X.
Das Rufzeichen kann in der JSON-Konfiguration und beim gezielten Anruf
ohne spitze Klammern eingetragen werden.

Ein CQ des Sonderrufzeichens sendet das vollständige Rufzeichen. Bei
Rapporten erscheint der Sonderruf als Hash, zum Beispiel
`W9XYZ <YW18FIFA> R-12`. Zur Vorstellung beim Antworten auf CQ und bei
Abschlussmeldungen kann das Sonderrufzeichen ausgeschrieben werden,
beispielsweise in `<W9XYZ> YW18FIFA RR73`. Die Klammern markieren
jeweils das gehashte Rufzeichen. Bei einem CQ mit Sonderrufzeichen
entfällt der Locator entsprechend dem Nachrichtenformat.

Die originale WSJT-X-Tabelle lernt vollständig empfangene Rufzeichen
im laufenden Prozess. Der Decoder verwendet zusätzlich das eigene
Rufzeichen und den gewählten QSO-Partner als Kontext. Ein unbekannter
Hash bleibt im Nachrichtentext als `<...>` sichtbar und löst ohne
aufgelöstes Rufzeichen keine automatische Antwort aus. Ein
Standard-QSO mit Sonderrufzeichen braucht auf der Gegenseite ein
Standardrufzeichen. [WSJT-X User Guide](https://wsjtx.github.io/wsjtx/guide-full.html#COMP-CALL)

## Tests und Herkunft

```bash
./build/examples/ft8-example --self-test tests/data
./build/examples/ft8-example --wav FT4 tests/data/ft4.wav
./build/examples/ft8-example --encode FT8 "CQ K1ABC FN42" /tmp/260101_120000.wav
```

Die Tests prüfen die beiden WSJT-X-Aufnahmen, FT4-/FT8-Codec-Loopback,
QSOs in beiden Rollen mit simuliertem Funkgerät, Antworten im unmittelbar
folgenden Slot, Abbruch, drei Wiederholungen, Qt-Start ohne Display und
48-kHz-Resampling. Die QSO-Tests spielen auch Sonderrufzeichen durch und
prüfen, wie unbekannte 12- und 22-Bit-Hashes durch Empfang des vollständigen
Rufzeichens aufgelöst werden. Die Beispielanwendung bindet die Bibliothek über das
installierte CMake-Paket ein.

Quelle ist [WSJT-X v3.0.2](https://github.com/WSJTX/wsjtx/tree/ccdfaf3c1c109010d15399674ce278167cfde848).
[UPSTREAM.json](vendor/wsjtx/UPSTREAM.json) enthält Quellpfade und Prüfsummen.
[cmake/Wsjtx.cmake](cmake/Wsjtx.cmake) erzeugt die angepassten Kopien im
Build-Verzeichnis. Der übernommene Code, die Bibliothek und die Beispiele
stehen unter [GPLv3](COPYING).


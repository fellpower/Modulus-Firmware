<p align="center">
  <img src="assets/modulus-firmware-hero.png" alt="Modulus Firmware – Tab5 CNC-Pendant" width="720">
</p>

<p align="center">
  <a href="https://www.youtube.com/watch?v=mvP2etHl_e0">
    <img src="https://img.youtube.com/vi/mvP2etHl_e0/maxresdefault.jpg" alt="Modulus-Projektvideo auf YouTube ansehen" width="720">
  </a>
</p>

<p align="center"><strong><a href="https://www.youtube.com/watch?v=mvP2etHl_e0">Modulus-Projektvideo ansehen</a></strong></p>

[English](README.md) · **Deutsch**

# Modulus Firmware

**Release:** v3.1.8-ota · **Branch:** `feature/tab5-ota` · **Lizenz:** [MIT](LICENSE)

**Community-Diskussion:** Im [Modulus-Thread auf Discord](https://discord.com/channels/648972213734604807/1540534494921105419) könnt ihr Fragen, Feedback und Erfahrungen zum Aufbau teilen.

**Danksagung:** Besonderer Dank an **Sae** und **Miklos** für die wiederholten
Tests der Tab5 ↔ S3-Funkverbindung und die Diagnose-Logs, die zur festen
Kanalsteuerung geführt haben.

Modulus macht das M5Stack Tab5 zum CNC-Pendant. Der P4 übernimmt Oberfläche und
Steuerungslogik, der C6 WLAN und ESP-NOW. Eine S3-Bridge verbindet das Pendant mit
der CNC-Steuerung. NanoH2 ist der optionale Zigbee-Hub.

## Verbindungs- und Pinübersicht

Die Grafik zeigt die kabelgebundenen Busse, Funkstrecken, Versorgung und die
aktuell verwendeten GPIOs von Tab5, NanoH2, S3-Bridge und externem Zigbee-Node.
Die dargestellte Relaisanbindung über den ULN2803A ist geplant und noch nicht
an der Hardware getestet.

![Modulus Verbindungs- und Pinübersicht](assets/modulus-connection-pin-overview.png)

## Installation und Updates

Die aktuellen Dateien stehen immer im [neuesten GitHub-Release](https://github.com/fellpower/Modulus-Firmware/releases/latest).
Der Reiter **Releases** enthält Images, Anleitung und Prüfsummen.

### Dateien des Releases v3.1.8

Dieses Release enthält Firmware für **M5Stack Tab5 (ESP32-P4)**, die
**generische ESP32-S3-DevKit-Bridge** und die **Seeed Studio XIAO ESP32-S3-Bridge**.
`full`-Images und `app`-/`ota`-Images haben unterschiedliche Einsatzzwecke:

| Datei | Hardware und Verwendung |
|-------|-------------------------|
| `modulus-tab5-full.bin` | Saubere USB-Installation/Wiederherstellung des Tab5-P4 bei `0x0`; ersetzt Bootloader, Partitionstabelle und App und löscht P4-Einstellungen im enthaltenen Bereich. |
| `modulus-tab5-app.bin` | Tab5-P4-App-Update über USB bei `0x10000` mit bestehender Release-Partitionstabelle; erhält NVS-Einstellungen und Kopplungsdaten. |
| `modulus-s3-generic-full.bin` | Erstinstallation/Wiederherstellung der generischen ESP32-S3-DevKit-Bridge über USB bei `0x0`; nur für das Generic-DevKit-Profil. |
| `modulus-s3-generic-ota.bin` | App-Image für die generische DevKit-Bridge über **M Panel → S3 Update**, sobald das OTA-Partitionslayout installiert ist. |
| `modulus-s3-xiao-full.bin` | Erstinstallation/Wiederherstellung der XIAO-ESP32-S3-Bridge über USB bei `0x0`; nur für das XIAO-Profil. |
| `modulus-s3-xiao-ota.bin` | XIAO-ESP32-S3-App-Image für **M Panel → S3 Update** nach der einmaligen Full-USB-Installation. |

Die vollständigen S3-Images enthalten Bootloader, Partitionstabelle, initiale
OTA-Metadaten und App. Der aufgefüllte Imagebereich überschreibt NVS; nach einem
Full-Flash müssen Bridge-Einstellungen und ESP-NOW-Kopplung neu eingerichtet
werden. S3-`ota`-Dateien enthalten nur die App und erhalten NVS sowie
Kopplungsdaten. **Ein Full-Image niemals über ein OTA-Menü installieren.**

### Reihenfolge und Installationsablauf

1. CNC-Bewegungen stoppen und den Hardware-Not-Aus erreichbar halten. Nur das
   Image für das exakte Zielboard laden und mit `SHA256SUMS.txt` prüfen.
2. Zuerst den **Tab5-P4** installieren/aktualisieren. Für Erstinstallation oder
   Wiederherstellung `modulus-tab5-full.bin` über USB bei `0x0` schreiben. Für
   ein normales Update mit vorhandener Release-Partitionstabelle nur
   `modulus-tab5-app.bin` bei `0x10000` schreiben; Flash nicht löschen. Diese
   P4-Version stellt den S3-Updater bereit.
3. Eine neue S3-Bridge einmalig über ihren USB-Seriell-Anschluss mit dem
   passenden `modulus-s3-*-full.bin` bei `0x0` installieren. Beim generischen
   DevKit den USB-UART-Port, beim XIAO USB Serial/JTAG verwenden. Ein Full-Flash
   setzt Bridge-Einstellungen und ESP-NOW-Kopplungsdaten zurück.
4. Für spätere S3-Updates genau ein passendes `modulus-s3-*-ota.bin` ins
   Hauptverzeichnis eines FAT-formatierten USB-A-Sticks kopieren und diesen an
   den Tab5 anschließen. Im **M Panel → S3 Update** nacheinander **Refresh USB →
   Check S3 image → Flash S3** wählen. Erfolgreichen Abschluss abwarten und dann
   **Restart S3** wählen. Das App-OTA erhält Bridge-NVS und Kopplungsdaten. Falls
   nötig, S3-MAC-Adresse und Funkkanal unter **Settings → Wireless** angleichen.

USB-Befehle, Portauswahl und Prüfsummen stehen außerdem in `FLASH-README.md` und
`SHA256SUMS.txt` des Releases. Full-Images sind für Erstinstallation oder
Wiederherstellung; App-/OTA-Images sind für normale Updates und erhalten
Einstellungen.

### Änderungen und bekannte Einschränkungen in v3.1.8

- Theme-gerechte Farben in Device Management, boardabhängige Auswahl der S3-
  UART-Pins und XIAO-D-Pin-Bezeichnungen in den UART-Einstellungen.
- Verbesserte Konfiguration der S3-UART-Pins und ESP-NOW-Lifecycle-Behandlung.
- Der Touchkontakt, der das schlafende/gedimmte Tab5-Display aufweckt, wird bis
  zum Loslassen vollständig unterdrückt und löst keine UI-Aktion aus.
- Gemeldete richtungsabhängig ungleichmäßige MPG-Bewegungen werden weiter
  untersucht. Dieses Release ändert weder Encoder-Zählung noch Jog-Distanz-
  Berechnung. Bewegung vor produktivem Einsatz bei sicher stillgesetzter
  Maschine prüfen.

Wenn ein externer Zigbee-Node nicht erreichbar bleibt oder nur zeitweise
kommuniziert, siehe die vorsichtige
[Anleitung zur Node-Wiederherstellung](docs/zigbee-node-recovery.md).

## S3-RGB-Status-LED

| LED-Anzeige | Bedeutung |
|-------------|-----------|
| Grün dauerhaft | Die ESP-NOW-Verbindung zum Tab5 steht |
| Kurz Cyan/Blaugrün | Daten wurden zur CNC-Steuerung gesendet oder von ihr empfangen; die Anzeige bleibt etwa 140 ms aktiv |
| Orange | ESP-NOW-Sendefehler |
| Violett blinkend | Suche nach dem eingestellten Funkkanal |
| Blau blinkend | Keine Verbindung; die normale Verbindungssuche läuft |
| Dunkles Amber | Der S3 startet noch |

Die S3-Bridge wertet den Maschinenzustand der CNC **nicht** aus. Insbesondere
bedeutet eine cyan- beziehungsweise blaugrüne Anzeige während eines Alarms nur,
dass Daten mit der Steuerung ausgetauscht werden. Sie ist keine Alarmanzeige des S3. Sobald die
Verbindung steht und kein Verkehr mit der Steuerung stattfindet, leuchtet die LED wieder
dauerhaft grün.

## Aus dem Quellcode bauen

ESP-IDF 6.0.1 und Zig 0.16 verwenden. P4 über `scripts/build_tab5.ps1` bauen;
das Skript wendet die nötigen ESP-IDF-/ESP-Hosted-Patches an. Kein direktes
`idf.py build` für den ersten P4-Build verwenden.

C6: `scripts/build_tab5_c6_modulus.ps1`, anschließend `network_adapter.bin` über
das Tab5-Menü installieren. Regressionstest: `python scripts/test_c6_ota.py`.
Weitere Architektur- und Entwicklerdetails stehen in der [englischen README](README.md).

## Sicherheit

Updates nur bei stillstehender Maschine durchführen. Der echte Maschinen-Not-Aus
bleibt die primäre Sicherheitseinrichtung; der Pendant-Not-Aus ersetzt ihn nicht.

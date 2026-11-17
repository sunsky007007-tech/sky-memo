#include "console.h"
#include "audio.h"
#include "board.h"
#include "clock.h"
#include "cloud.h"
#include "epd.h"
#include "net.h"
#include "queue.h"
#include "store.h"
#include "ui.h"
#include "wifistore.h"

#include <Preferences.h>
#include <SD_MMC.h>
#include <WiFi.h>
// Command buffer. Sized for the longest practical command: "W 1 <ssid> <pass>"
// needs room for a 32-char SSID plus a 64-char password plus the prefix. The
// original 24 bytes silently truncated anything longer, which made the W command
// store a 7-character password and fail authentication with MIC_FAILURE.
static char line[160];
static size_t lineLen = 0;

static void freeSpace() {
    if (!sdReady()) {
        Serial.println("no SD card");
        return;
    }
    uint8_t cardType = SD_MMC.cardType();
    if (cardType == CARD_NONE) {
        Serial.println("no card");
        return;
    }
    uint64_t total = SD_MMC.totalBytes();
    uint64_t used = SD_MMC.usedBytes();
    Serial.printf("used %llu of %llu bytes, free %llu\n",
                  (unsigned long long)used, (unsigned long long)total,
                  (unsigned long long)(total > used ? total - used : 0));
}

static void usage() {
    Serial.println("commands: l=list  a=del audio  s=del sidecars  x=del all  d=space");
    Serial.println("          c <file>=show  p <file>=parse  r <base|all>=reprocess LLM (skip ASR)");
    Serial.println("          n=rename  q=pending queue  t=selftest  w=clock  wr=reset rtc");
    Serial.println("          i=net info  ?=scan wifi  j=reset wifi creds  k=probe");
    Serial.println("          R=repaint  e=epd test  h=loop heartbeat  g=key levels");
    Serial.println("          T=access token  Tr=rotate token  z=idle timeout");
    Serial.println("          N=wipe settings (factory reset, keeps the card)");
    Serial.println("          M auto=swap MAC (to test an AP blocking us)  M=undo");
    Serial.println("          A=ask today  A2=ask this week");
    Serial.println("          S=rescan notes from card");
    Serial.println("          K <keys>=press keys (b/p BOOT/PWR 0.12s, n/m 0.3s, B BOOT hold, ',' pause)  K=ui state");
    Serial.println("          E=black box: key timings, stalls, sleeps, boots (kept on the device)");
    Serial.println("          F=dump the frame on the panel  C=full clean (flash, clears ghosting)");
    Serial.println("          Zt [b|p]=sleep + timed wake");
    Serial.println("test aids:");
    Serial.println("          p=portal toggle  v=park station  o=away from all wifi");
    Serial.println("          y=return  O <n>=outage for n wakes");
}

static void run(const char *cmd) {
    if (cmd[0] == 't') {
        // "t" paints the display self-test page.
        uiSelfTest(uiCanvas());
        epdShow(uiCanvas().getBuffer());
        Serial.println("selftest drawn");
        return;
    }
    if (!strncmp(cmd, "wfile ", 6)) {
        // "wfile <name>" then one JSON/text line, writes that file on the card.
        const char *name = cmd + 6;
        while (*name == ' ') name++;
        if (!name[0]) {
            Serial.println("usage: wfile <name>");
            return;
        }
        Serial.printf("wfile %s: send one line\n", name);
        String body;
        uint32_t t0 = millis();
        while (millis() - t0 < 15000) {
            while (Serial.available()) {
                char ch = (char)Serial.read();
                if (ch == '\n' || ch == '\r') {
                    if (body.length()) goto got_wfile_body;
                    continue;
                }
                body += ch;
                if (body.length() > 4000) {
                    Serial.println("too long");
                    return;
                }
            }
            delay(10);
        }
        Serial.println("timeout");
        return;
    got_wfile_body:
        char path[80];
        if (!resolveNoteFile(name, path, sizeof(path))) {
            snprintf(path, sizeof(path), "/fieldnote/calendar/%s", name);
        }
        File f = SD_MMC.open(path, FILE_WRITE);
        if (!f) {
            Serial.printf("open fail %s\n", path);
            return;
        }
        f.print(body);
        f.close();
        Serial.printf("wrote %u bytes -> %s\n", (unsigned)body.length(), path);
        scanAudioFiles();
        return;
    }
    if (!strcmp(cmd, "w") || !strcmp(cmd, "wr")) {
        // "w" reports the clock; "wr" also resets the RTC from SNTP.
        if (!strcmp(cmd, "wr")) {
            clockResetRtc();
        }
        char iso[24] = "";
        char today[16] = "";
        clockNowIso(iso, sizeof(iso));
        clockDateIso(today, sizeof(today));
        Serial.printf("clock %s (%s) %s\n", today[0] ? today : "?", clockWeekday(),
                      clockValid() ? "sntp-synced" : "rtc only");
        Serial.printf("now   %s\n", iso[0] ? iso : "unknown");
        return;
    }
    if (cmd[0] == 'r' && cmd[1] == ' ') {
        // "r note004" re-runs LLM only (reuses .txt / .asr.json; skips ASR).
        const char *name = cmd + 2;
        while (*name == ' ') name++;
        if (!strcmp(name, "all")) {
            // Walk every box (and the legacy flat root), re-filing via LLM only.
            // Skip tts.wav and meta-only occurrence stubs (no audio / no text).
            const char *dirs[] = {
                "/fieldnote/calendar", "/fieldnote/todos", "/fieldnote/notes", "/fieldnote"};
            for (const char *dirPath : dirs) {
                File dir = SD_MMC.open(dirPath);
                if (!dir) continue;
                File entry = dir.openNextFile();
                while (entry) {
                    const char *nm = entry.name();
                    const char *base = nm;
                    const char *slash = strrchr(nm, '/');
                    if (slash && slash[1]) base = slash + 1;
                    bool isWav = strlen(base) > 4 && !strcasecmp(base + strlen(base) - 4, ".wav");
                    if (isWav && strcmp(base, "tts.wav") != 0) {
                        char stem[24];
                        snprintf(stem, sizeof(stem), "%.*s", (int)(strlen(base) - 4), base);
                        Serial.printf("[reprocess] %s\n", stem);
                        int rc = cloudReprocessToKind(stem);
                        Serial.printf("[reprocess] %s rc=%d\n", stem, rc);
                    }
                    entry.close();
                    entry = dir.openNextFile();
                }
                dir.close();
            }
            return;
        }
        // Same path as `r all`: re-file into the box the model chose. Multi-day
        // schedules stay on one note (dues[]); clones are no longer created.
        int rc = cloudReprocessToKind(name);
        Serial.printf("[reprocess] %s rc=%d err=%s\n", name, rc, cloudError());
        return;
    }
    if (cmd[0] == 'p' && cmd[1] == ' ') {
        // "p <file>" re-parses a stored ASR reply with the live parser.
        const char *name = cmd + 2;
        while (*name == ' ') name++;
        parseAsrFile(Serial, name);
        return;
    }
    if (cmd[0] == 'c' && cmd[1] == ' ') {
        // "c <filename>" dumps a text file, capped so a WAV cannot flood us.
        const char *name = cmd + 2;
        while (*name == ' ') name++;
        dumpNoteFile(Serial, name, 6000);
        return;
    }
    if (!strcmp(cmd, "c")) {
        // "c" cycles to the next saved network, the same path the BOOT gesture
        // takes on the Settings page. Lets the switch be observed over serial.
        int idx = netCycleProfile();
        Serial.printf("cycle -> %d\n", idx);
    } else if (!strcmp(cmd, "v")) {
        // "v" parks the station on a non-existent SSID so the portal's idle
        // timeout and the address-loss recovery can be observed without the
        // "station is up" rule firing first.
        //
        // Purely a test aid; the saved profiles are untouched, and the retry
        // loop puts the device back on the configured network by itself. Use
        // "vr" to restore immediately instead of waiting for that.
        WiFi.disconnect(true, true);
        delay(200);
        WiFi.mode(WIFI_STA);
        WiFi.begin("no-such-network-for-test", "x");
        Serial.println("station parked on a bogus SSID");
    } else if (!strcmp(cmd, "o")) {
        // "o" rehearses being away from every saved network: the probe reports no
        // match, the device sleeps and retries on its backoff, and the header
        // shows the struck icon. Credentials are untouched, so "y" gets back.
        if (netOnline()) {
            Serial.println("dropping the link first so the offline path runs");
            netPretendOutOfRange(true);
            WiFi.disconnect(false, false);
        } else {
            netPretendOutOfRange(true);
        }
        Serial.println("away from all saved networks (o again/'y' to return)");
    } else if (cmd[0] == 'O' && cmd[1] == ' ') {
        // "O 3" simulates an outage that ends after 3 probe wakes, so the return
        // path can be observed with no further intervention at all.
        int wakes = atoi(cmd + 2);
        if (wakes < 1) wakes = 1;
        if (netOnline()) WiFi.disconnect(false, false);
        netPretendOutOfRangeFor(wakes);
        Serial.printf("simulated outage: %d wake(s), then it should reconnect "
                      "on its own\n", wakes);
    } else if (!strcmp(cmd, "y")) {
        // "y" rehearses the other direction: known network comes back into range
        // and the probe should find it on the next wake without help.
        netPretendOutOfRange(false);
        Serial.println("saved networks visible again; next probe should match");
    } else if (!strncmp(cmd, "W ", 2)) {
        // "W <slot> <ssid> <pass>" writes a profile without needing the web page.
        // The setup portal is the normal way in, but it needs the device to have a
        // browser reachable, which is exactly what is missing when the saved
        // credentials are wrong or empty.
        //
        // The SSID may be quoted, because real network names contain spaces:
        //   W 1 "My Hotspot" example-pass
        //   W 1 MyNetwork MyPassword
        // Without quoting there is no way to enter a two-word SSID at all, since the
        // parser splits on spaces.
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", cmd + 2);
        char *p = buf;
        int slot = atoi(p);
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;

        char ssid[40] = "";
        if (*p == '"') {
            p++;
            size_t n = 0;
            while (*p && *p != '"' && n < sizeof(ssid) - 1) ssid[n++] = *p++;
            ssid[n] = 0;
            if (*p == '"') p++;
        } else {
            size_t n = 0;
            while (*p && *p != ' ' && n < sizeof(ssid) - 1) ssid[n++] = *p++;
            ssid[n] = 0;
        }
        while (*p == ' ') p++;
        char *pass = p;

        if (slot >= 0 && slot < kMaxWifiProfiles && ssid[0]) {
            wifiSetProfile(slot, ssid, pass);
            Serial.printf("slot %d = \"%s\" passlen=%u\n", slot, ssid,
                          (unsigned)strlen(pass));
        } else {
            Serial.println("usage: W <slot 0-4> <ssid|\"ssid with spaces\"> <pass>");
        }
    } else if (cmd[0] == 'M') {
        // "M auto" derives a replacement MAC; an explicit address works too; "M"
        // clears it. Applies on reboot only, because the driver refuses the change
        // once the interface is up.
        const char *arg = cmd + 1;
        while (*arg == ' ') arg++;
        netSetMacOverride(*arg ? arg : "");
        Serial.printf("current MAC: %s\n", netMacStatus());
    } else if (!strcmp(cmd, "N")) {
        // "N" erases the whole settings namespace, leaving the device as it ships.
        //
        // Needed to exercise the first-run path on hardware that has already been
        // configured: without it "no saved network" can only be tested by wiping the
        // flash. Notes on the card are untouched -- this only clears preferences.
        Serial.println("erasing settings namespace and restarting");
        {
            Preferences p;
            p.begin("fieldnote", false);
            p.clear();
            p.end();
        }
        {
            Preferences p;
            p.begin("sky", false);
            p.clear();
            p.end();
        }
        delay(300);
        ESP.restart();
    } else if (!strcmp(cmd, "T")) {
        // "T" prints the web access token; "Tr" rotates it, which invalidates every
        // browser that already has the page open.
        if (cmd[1] == 'r') {
            netRotateToken();
            Serial.println("token rotated");
        } else {
            Serial.printf("access token: %s\n", netAccessToken());
        }
    } else if (!strcmp(cmd, "Rb")) {
        // "Rb" restarts without touching settings. Needed after storing a MAC
        // override, which the driver only accepts before the interface is created.
        Serial.println("restarting");
        delay(200);
        ESP.restart();
    } else if (!strcmp(cmd, "R")) {
        // "R" repaints the current page. Cheap way to check the UI renders what
        // the firmware thinks it does, without pressing keys.
        Serial.println("repainting current page");
        repaintNow();
    } else if (!strcmp(cmd, "e")) {
        // "e" paints an unmistakable test pattern: full black with a white block
        // and a large digit. Used to prove the panel itself responds, when the
        // normal screens change too little to notice (the home cursor is only a
        // few pixels of highlight).
        GFXcanvas1 &c = uiCanvas();
        static int phase = 0;
        c.fillScreen(phase & 1);
        if (!(phase & 1)) {
            c.fillRect(40, 40, 120, 120, 0);
            c.setTextColor(1);
        } else {
            c.setTextColor(0);
        }
        c.setFont(NULL);
        c.setTextSize(4);
        c.setCursor(78, 116);
        c.print((char)('0' + (phase % 10)));
        epdShow(c.getBuffer());
        Serial.printf("epd test pattern phase %d\n", phase % 10);
        phase++;
    } else if (!strcmp(cmd, "h")) {
        // "h" toggles a one-line-per-second heartbeat from loop(). If it stops
        // printing, the loop is blocked somewhere; if it keeps printing while a
        // key does nothing, the press is not reaching the input handling.
        gLoopHeartbeat = !gLoopHeartbeat;
        Serial.printf("loop heartbeat: %s\n", gLoopHeartbeat ? "on" : "off");
    } else if (!strcmp(cmd, "g")) {
        // "g" reports the raw key pin levels, so an unresponsive key can be told
        // apart from a UI problem without a multimeter.
        Serial.printf("BOOT(gpio%d)=%d PWR(gpio%d)=%d idle timeout=%lu s\n",
                      PIN_BOOT, digitalRead(PIN_BOOT),
                      PIN_PWR, digitalRead(PIN_PWR),
                      (unsigned long)idleSleepSeconds());
    } else if (!strncmp(cmd, "gs", 2)) {
        // "gs" samples both key pins for a few seconds, so a press can be observed
        // from the host instead of guessed at. Prints only level changes.
        Serial.println("sampling keys for 10 s, press them now");
        int lastB = -1, lastP = -1;
        uint32_t start = millis();
        while (millis() - start < 10000) {
            int b = digitalRead(PIN_BOOT);
            int p = digitalRead(PIN_PWR);
            if (b != lastB || p != lastP) {
                Serial.printf("  t=%lums BOOT=%d PWR=%d\n",
                              (unsigned long)(millis() - start), b, p);
                lastB = b;
                lastP = p;
            }
            delay(5);
        }
        Serial.println("sampling done");
    } else if (cmd[0] == 'z') {
        // "z" shows the idle timeout, "z 120" sets it to two minutes.
        const char *arg = cmd + 1;
        while (*arg == ' ') arg++;
        if (*arg) {
            int secs = atoi(arg);
            if (secs > 0) setIdleSleepSeconds((uint32_t)secs);
            else Serial.println("usage: z [seconds]");
        } else {
            Serial.printf("idle sleep timeout: %lu s\n",
                          (unsigned long)idleSleepSeconds());
        }
    } else if (!strcmp(cmd, "vr")) {
        netRestoreProfile();
        Serial.println("restoring saved profile");
    } else if (!strcmp(cmd, "p")) {
        // "p" toggles the setup portal, so the auto-close can be observed
        // without pressing buttons and guessing at timing.
        if (netPortalOpen()) {
            netStopPortal();
            Serial.println("portal off");
        } else {
            netStartPortal();
            Serial.printf("portal on, uptime %lu ms\n", (unsigned long)millis());
        }
    } else if (!strcmp(cmd, "P")) {
        // "P" replays the cached TTS file without asking the model again.
        //
        // Audio quality is the one thing that cannot be judged from a log, and the
        // full ask path costs 10-20 s per attempt. Replaying the WAV that is already
        // on the card makes it possible to iterate on playback alone.
        Serial.println("playing /fieldnote/tts.wav");
        int rc = audioPlayWavResampled("/fieldnote/tts.wav");
        Serial.printf("play rc=%d\n", rc);
    } else if (!strcmp(cmd, "P2")) {
        // "P2" plays the same file ignoring its header rate, straight at 16 kHz.
        // Comparing the two says whether the fault is the codec clock or the samples.
        Serial.println("playing at 16 kHz regardless of header");
        int rc = audioPlayWavForceRate("/fieldnote/tts.wav", 16000);
        Serial.printf("play rc=%d\n", rc);
    } else if (!strcmp(cmd, "A")) {
        // "A" runs the ASK flow, the same path a BOOT double tap takes.
        //
        // The gesture is the one thing that cannot be checked from the serial log,
        // and a wrong double-tap window is invisible until someone is holding the
        // device. This lets the whole request/answer path be verified first, so a
        // failure afterwards is known to be the gesture rather than the network.
        Serial.println("ask(today): running the BOOT double-tap path");
        askFromConsole();
    } else if (!strcmp(cmd, "A2")) {
        // "A2" runs the week question, the PWR double-tap path.
        Serial.println("ask(week): running the PWR double-tap path");
        askWeekFromConsole();
    } else if (!strcmp(cmd, "i")) {
        netDebugInfo();
    } else if (!strcmp(cmd, "j")) {
        netResetCredentials();
    } else if (!strcmp(cmd, "k")) {
        netProbe();
    } else if (!strcmp(cmd, "s2")) {
        netShowApSecurity();
    } else if (!strcmp(cmd, "?")) {
        netScan();
    } else if (!strcmp(cmd, "S")) {
        // "S" re-reads every meta.json into RAM.
        //
        // The index is built once at boot, so a fix to how a field is parsed cannot
        // be observed until the device is power-cycled. Reflashing resets the chip,
        // but not the card, and being able to rescan makes it possible to compare
        // "before the fix" and "after the fix" without a full boot cycle in between.
        int n = scanAudioFiles();
        Serial.printf("rescanned: %d note(s)\n", n);
    } else if (!strcmp(cmd, "l")) {
        listNoteFiles(Serial);
    } else if (!strcmp(cmd, "q")) {
        // "q" reports the pending queue and tries to drain it immediately.
        char names[16][24];
        int n = listPending(names, 16);
        Serial.printf("%d pending note(s)\n", n);
        for (int i = 0; i < n; i++) {
            Serial.printf("  %s (tries %d)\n", names[i], pendingFailures(names[i]));
        }
        if (n > 0) {
            Serial.println("draining...");
            queueLoop();
            Serial.printf("now %d pending\n", pendingCount());
        }
    } else if (!strcmp(cmd, "n")) {
        // "n" renames existing notes to the <kind><NNN> scheme.
        int n = renameToKindScheme();
        if (n < 0) Serial.println("no SD card");
        else Serial.printf("renamed %d note(s)\n", n);
    } else if (!strcmp(cmd, "a")) {
        int n = deleteNoteFiles(true, false);
        if (n < 0) Serial.println("no SD card");
        else Serial.printf("deleted %d audio file(s)\n", n);
    } else if (!strcmp(cmd, "s")) {
        int n = deleteNoteFiles(false, true);
        if (n < 0) Serial.println("no SD card");
        else Serial.printf("deleted %d sidecar file(s)\n", n);
    } else if (!strcmp(cmd, "x")) {
        int n = deleteNoteFiles(true, true);
        if (n < 0) Serial.println("no SD card");
        else Serial.printf("deleted %d file(s)\n", n);
    } else if (!strcmp(cmd, "d")) {
        freeSpace();
    } else if (cmd[0] == 'K') {
        // "K bbp" presses keys: b = BOOT tap, p = PWR tap, B = BOOT hold, "," = a
        // pause. "K" alone reports where the UI is. See simulateKeys().
        const char *arg = cmd + 1;
        while (*arg == ' ') arg++;
        if (*arg) simulateKeys(arg);
        else printUiState();
    } else if (!strcmp(cmd, "E")) {
        // The on-device record of key timings, stalls, sleeps and boots.
        diagDump();
    } else if (!strcmp(cmd, "F")) {
        // "F" dumps the frame that is on the panel as hex, one row per line, so a
        // host can turn it back into a picture (tools/ui_walk.py does).
        const uint8_t *f = epdLastFrame();
        if (!f) {
            Serial.println("no frame shown yet");
        } else {
            Serial.println("FRAME BEGIN");
            char row[EPD_W / 4 + 1];
            for (int y = 0; y < EPD_H; y++) {
                for (int x = 0; x < EPD_W / 8; x++) {
                    snprintf(row + x * 2, 3, "%02X", f[y * (EPD_W / 8) + x]);
                }
                Serial.println(row);
            }
            Serial.println("FRAME END");
        }
    } else if (!strcmp(cmd, "C")) {
        // Full-waveform clean of whatever is already on the glass. Use when
        // differential residue has made the panel grainy; flashes ~1.9 s.
        const uint8_t *f = epdLastFrame();
        if (!f) {
            Serial.println("no frame shown yet");
        } else {
            Serial.println("full clean…");
            epdForceFull(f);
            Serial.println("full clean done");
        }
    } else if (!strncmp(cmd, "Zt", 2)) {
        // "Zt b" sleeps now and wakes three seconds later as if BOOT had been
        // pressed ("Zt p" for PWR, "Zt" for a wake with no key), to exercise the
        // wake path with nobody at the device.
        const char *arg = cmd + 2;
        while (*arg == ' ') arg++;
        Serial.println("sleeping, timer wake in 3 s");
        testSleepWake(*arg);
    } else {
        usage();
    }
}

void consoleBegin() {
    Serial.println("type l, a, s, x or d then Enter");
    usage();
}

void consoleLoop() {
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\r') continue;
        if (c == '\n') {
            line[lineLen] = 0;
            if (lineLen) {
                // Somebody just typed this, so somebody is reading: let the answer
                // wait for the host instead of being cut short (a frame dump is
                // 10 KB). Back to never-blocking afterwards -- see setup().
                Serial.setTxTimeoutMs(100);
                run(line);
                Serial.setTxTimeoutMs(0);
            }
            lineLen = 0;
            continue;
        }
        if (lineLen + 1 < sizeof(line)) line[lineLen++] = c;
    }
}

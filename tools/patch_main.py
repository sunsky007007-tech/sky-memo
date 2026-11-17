#!/usr/bin/env python3
"""Rewrite the navigation half of src/main.cpp for the four-box menu.

Navigation state moves from a single Memos list to a current box plus a
selection inside that box. Rewriting the block wholesale is clearer than a
dozen small edits to code that mixes page state, index bounds and button
handling.
"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
PATH = os.path.join(HERE, "..", "src", "main.cpp")

NEW_NAV = r'''
// ---------------------------------------------------------------- navigation

static Kind currentBox = Kind::Note;
static int listIndex = 0;
static int listScroll = 0;

static int boxCount() { return memoCount(currentBox); }

static void present() {
    const char *status = "";
    if (page == Page::Record || page == Page::Home) status = recordStatus;
    if (page == Page::Settings) status = netStatus();
    if (page == Page::List) {
        int total = boxCount();
        // Keep the selection on screen and inside the box.
        if (listIndex >= total) listIndex = total > 0 ? total - 1 : 0;
        if (listIndex < 0) listIndex = 0;
        if (listIndex < listScroll) listScroll = listIndex;
        if (listIndex >= listScroll + 5) listScroll = listIndex - 4;
        if (listScroll < 0) listScroll = 0;
        uiList(canvas, currentBox, listIndex, listScroll, total);
    } else {
        uiDraw(canvas, page, menuIndex, status);
    }
    epdShow(canvas.getBuffer());
    painted = true;
}

static void openMenuRow() {
    if (menuIndex == 3) {
        page = Page::Settings;
        return;
    }
    currentBox = menuKind(menuIndex);
    listIndex = 0;
    listScroll = 0;
    page = Page::List;
}

static void playSelected() {
    int total = boxCount();
    if (total <= 0) {
        showNotice("Empty", kindLabel(currentBox));
        return;
    }
    const MemoItem *m = memoAt(currentBox, listIndex);
    if (!m) {
        showNotice("Not found", "");
        return;
    }
    char path[64];
    notePath(path, sizeof(path), m->kind, m->file, ".wav");
    if (!SD_MMC.exists(path)) {
        // Fall back to the flat legacy location before giving up.
        snprintf(path, sizeof(path), "%s/%s.wav", sdRoot() + 9, m->file);
        if (!SD_MMC.exists(path)) {
            showNotice("No audio", m->file);
            return;
        }
    }
    showPlaying(listIndex + 1, m->title, "playing");
    int played = audioPlayWav(path);
    if (played == 0) showPlaying(listIndex + 1, m->title, "cannot play");
    else if (played < 0) showPlaying(listIndex + 1, m->title, "silent file");
}
'''

NEW_LOOP = r'''
void loop() {
    netLoop();
    clockLoop();
    consoleLoop();

    bool bootDown = digitalRead(PIN_BOOT) == LOW;
    bool pwrDown = digitalRead(PIN_PWR) == LOW;
    if (!bootDown && !pwrDown) return;
    delay(25);
    bootDown = digitalRead(PIN_BOOT) == LOW;
    pwrDown = digitalRead(PIN_PWR) == LOW;
    if (!bootDown && !pwrDown) return;

    if (pwrDown) {
        uint32_t t0 = millis();
        while (digitalRead(PIN_PWR) == LOW && millis() - t0 < 1600) delay(10);
        if (digitalRead(PIN_PWR) == LOW) powerOff();

        if (page == Page::List) {
            // PWR plays the highlighted note, then returns to the list.
            playSelected();
            waitRelease(PIN_PWR);
            present();
            return;
        }
        if (page == Page::Home) enterSleep();
        page = (page == Page::Menu) ? Page::Home : Page::Menu;
        present();
        waitRelease(PIN_PWR);
        return;
    }

    uint32_t t0 = millis();
    // Recording only arms on the home and record pages, so holding BOOT to go
    // back from a list never starts a recording by accident.
    const bool holdRecords = page == Page::Home || page == Page::Record;
    const uint32_t armMs = holdRecords ? 220 : 450;
    while (digitalRead(PIN_BOOT) == LOW && millis() - t0 < armMs) delay(10);
    const bool still = digitalRead(PIN_BOOT) == LOW;
    uint32_t held = millis() - t0;
    if (held < 40) return;

    if (holdRecords) {
        if (!still) {
            if (page == Page::Home) {
                page = Page::Menu;
                present();
            }
            delay(30);
            return;
        }
        captureFromHold();
        return;
    }

    while (digitalRead(PIN_BOOT) == LOW && millis() - t0 < 5000) delay(10);
    held = millis() - t0;
    delay(30);

    if (page == Page::List) {
        if (held < 450) {
            int total = boxCount();
            if (total > 0) listIndex = (listIndex + 1) % total;
            present();
            return;
        }
        page = Page::Menu;
        present();
        return;
    }
    if (page == Page::Menu) {
        if (held < 450) {
            menuIndex = (menuIndex + 1) % kMenuCount;
            present();
            return;
        }
        openMenuRow();
        present();
        return;
    }
    if (page == Page::Settings) {
        Serial.println("[wifi] starting setup portal, join AP 'FieldNote' / 'fieldnote'");
        netStartPortal();
        present();
        Serial.printf("[wifi] portal up at %s\n", netStatus());
    }
}
'''


def cut(src, start_marker, end_marker):
    i = src.index(start_marker)
    j = src.index(end_marker, i)
    return i, j


def main():
    src = open(PATH).read()

    # 1) Replace the old present()/playSelected()/openMenuItem() helpers with
    #    the box-aware versions. They sit between captureFromHold and setup.
    old_present_start = src.index("static void present()")
    old_present_end = src.index("static void holdLatch()")
    src = src[:old_present_start] + NEW_NAV.strip() + "\n\n" + src[old_present_end:]

    # 2) Drop the now-duplicated old helpers.
    for name in ["static void openMenuItem()", "static void playSelected()", "static void confirmTag()"]:
        if name in src:
            i = src.index(name)
            depth = 0
            began = False
            end = None
            for j in range(i, len(src)):
                if src[j] == "{":
                    depth += 1
                    began = True
                elif src[j] == "}":
                    depth -= 1
                    if began and depth == 0:
                        end = j + 1
                        break
            if end:
                src = src[:i] + src[end:]

    # 3) Replace loop().
    i = src.index("void loop() {")
    depth = 0
    began = False
    end = None
    for j in range(i, len(src)):
        if src[j] == "{":
            depth += 1
            began = True
        elif src[j] == "}":
            depth -= 1
            if began and depth == 0:
                end = j + 1
                break
    src = src[:i] + NEW_LOOP.strip() + src[end:]

    open(PATH, "w").write(src)
    print("patched main.cpp navigation")


if __name__ == "__main__":
    main()

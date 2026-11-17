// Host-side check of the Settings status state machine.
//
// Two kinds of transient note share one buffer, and they expire differently:
//
//   switch note   - "Connecting to X". Must stop the instant the link is up,
//                   because either the switch landed or it fell back, and the
//                   address is the more useful thing to show. This was the bug:
//                   a switch note survived completion and kept hiding the
//                   address, so a connected device looked stuck mid-switch.
//   other note    - hotspot confirmations. Unrelated to the link, so they just
//                   expire.
#include <cstdio>
#include <cstring>
#include <string>

static int failures = 0;
static const unsigned long kNoteLife = 45000UL;

struct Settings {
    std::string note;
    unsigned long noteAt = 0;
    bool isSwitch = false;

    // Mirrors the branch in present().
    bool showNote(bool online, unsigned long now) const {
        if (note.empty()) return false;
        bool stale = isSwitch && online;
        if (stale) return false;
        return (now - noteAt) < kNoteLife;
    }
};

static void expect(const char *label, bool got, bool want) {
    bool ok = got == want;
    if (!ok) failures++;
    printf("%-56s %-5s %s\n", label, got ? "note" : "addr", ok ? "ok" : "FAIL");
}

int main() {
    printf("== switch note ==\n");
    {
        Settings s{"Connecting to MyNetwork", 1000, true};
        expect("in flight, not online", s.showNote(false, 5000), true);
    }
    {
        Settings s{"Connecting to OtherNet", 1000, true};
        expect("switch landed, link up", s.showNote(true, 5000), false);
    }
    {
        Settings s{"Connecting to nowhere", 1000, true};
        expect("failed switch, no link, within window", s.showNote(false, 30000), true);
    }
    {
        Settings s{"Connecting to nowhere", 1000, true};
        expect("failed switch, window elapsed", s.showNote(false, 1000 + kNoteLife + 1), false);
    }
    {
        Settings s{"Connecting to nowhere", 1000, true};
        expect("exactly at the window edge", s.showNote(false, 1000 + kNoteLife), false);
    }
    {
        Settings s{"Connecting to nowhere", 1000, true};
        expect("just inside the window", s.showNote(false, 1000 + kNoteLife - 1), true);
    }

    printf("\n== other notes are unaffected by the link ==\n");
    {
        Settings s{"Hotspot on 192.168.4.1", 1000, false};
        expect("hotspot note while online", s.showNote(true, 5000), true);
    }
    {
        Settings s{"Hotspot stopped", 1000, false};
        expect("hotspot note while offline", s.showNote(false, 5000), true);
    }
    {
        Settings s{"Hotspot on 192.168.4.1", 1000, false};
        expect("hotspot note expires", s.showNote(true, 1000 + kNoteLife + 1), false);
    }
    {
        Settings s{"No saved networks", 1000, false};
        expect("no-networks note while offline", s.showNote(false, 2000), true);
    }

    printf("\n== empty buffer ==\n");
    {
        Settings s;
        expect("no note", s.showNote(true, 5000), false);
        expect("no note, offline", s.showNote(false, 5000), false);
    }

    printf("\n%s\n", failures == 0 ? "all settings-state checks passed"
                                   : "SETTINGS STATE HAS A PROBLEM");
    return failures == 0 ? 0 : 1;
}

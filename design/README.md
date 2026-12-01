# Design assets

Older PNG mockups (`screens/`, `fixed/`, `unified*`, sheet composites) and HTML
web prototypes were removed: they still showed Home as **CALENDAR / TODO**, a
**NOTE** brand header, and footer gesture hints that the firmware no longer
draws.

**Current on-device UI** (source of truth: `src/ui.cpp`, `src/main.cpp`):

| Screen | Content |
|---|---|
| Home | Brand `SKY`, date/time, **TODAY**, rows **TASKS** / **TODOS** / **MENU** |
| Menu | CALENDAR / TODOS / NOTES / SYNC / SETTINGS |
| Ask | Status progress, then **FROM MEMORY** paged answer |
| Settings | Wi-Fi, IP, token, battery, version |

Gestures are physical only (BOOT / PWR); they are not printed on the Home
footer. Ask Week is **next 7 days after today**, not “the rest of the calendar
week”.

For layouts and behaviour, use:

- [`docs/软件说明书.md`](../docs/软件说明书.md) — UI + keys + LLM
- [`docs/设计文档.md`](../docs/设计文档.md) — architecture
- Host layout checks under `tools/check_*_layout.py` (keep in sync with `ui.cpp`)

Re-capture device screenshots into `docs/evidence/` when doing a UI regression
pass; do not restore the deleted mockup trees unless they match `ui.cpp`.

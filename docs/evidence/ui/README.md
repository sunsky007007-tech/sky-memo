# UI illustrations for §4

| File | Kind | Screen |
|---|---|---|
| `item_calendar.png` | device frame | Item (CALENDAR) |
| `item_todos.png` | device frame | Item (TODOS) |
| `ask_answer.png` | device frame | Ask answer (FROM MEMORY) |
| `home.png` … `settings.png` | layout schematic | Home / Menu / List / Record / Stage / Ask working / Settings |

Replace schematics with `tools/ui_walk.py` captures when the device is connected, e.g.:

```bash
python3 tools/ui_walk.py --out docs/evidence/ui home= menu=b,b,p
```

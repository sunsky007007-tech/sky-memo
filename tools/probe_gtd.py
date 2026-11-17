#!/usr/bin/env python3
"""Compare the GTD-style taxonomy against the current 5-way `kind`.

Same sentences as tools/probe_kind.py, so the two runs are directly
comparable. The point is empirical: which taxonomy produces stable, mutually
exclusive answers on notes where the boundary is genuinely arguable.
"""
import json
import os
import re
import urllib.request

HEADER = os.path.join(os.path.dirname(__file__), "..", "include", "secrets.h")
KEY = re.search(r'SKY_API_KEY\s+"([^"]+)"', open(HEADER).read()).group(1)

# The GTD decision tree from the reference card, expressed as a prompt.
# Two orthogonal questions, answered in order.
SYSTEM = (
    "You file a short spoken note into a four-box system. Reply with a single JSON object, nothing else.\n"
    "First ask: does this require me to DO something?\n"
    "  - If yes, ask: does it happen at a FIXED TIME?\n"
    "      * fixed time  -> kind \"calendar\"  (a meeting, an appointment, a deadline on a date)\n"
    "      * no fixed time -> kind \"todo\"    (an errand, a chore, something to get done)\n"
    "  - If no action is needed, ask: is it worth keeping for later?\n"
    "      * reference material or an idea to reuse -> kind \"note\"\n"
    "      * something I still have to read or watch -> kind \"readlater\"\n"
    "Fields: title (short, same language as the note), kind, "
    "due (ISO 8601 like 2026-11-14T15:00, or null when there is no fixed time), "
    "summary (one sentence), topics (2 to 5 short tags)."
)

NOTES = [
    ("明天下午三点开会讨论预算", "calendar"),
    ("今晚买猫粮", "todo"),
    ("仓库货架可以换成滑轨", "note"),
    ("记一下这个螺丝是 M3 乘 8", "note"),
    ("今天测试了一下录音功能", "note"),
    ("下周找时间把固件更新了", "todo"),
    ("周五交季度报告", "calendar"),
    ("这个项目感觉要延期", "note"),
    ("提醒我出门带钥匙", "todo"),
    ("上次那家店的牛肉面很好吃", "note"),
    ("那篇讲 ESP32 省电的文章还没看", "readlater"),
    ("十一月二十号上午十点体检", "calendar"),
]


def ask(note):
    body = {
        "model": "qwen3.7-plus",
        "messages": [
            {"role": "system", "content": SYSTEM},
            {"role": "user", "content": "File this note:\n" + note},
        ],
        "response_format": {"type": "json_object"},
        "enable_thinking": False,
        "temperature": 0.2,
        "stream": False,
    }
    req = urllib.request.Request(
        "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions",
        data=json.dumps(body).encode(),
        headers={"Authorization": "Bearer " + KEY, "Content-Type": "application/json"},
    )
    with urllib.request.urlopen(req, timeout=90) as r:
        payload = json.load(r)
    content = payload["choices"][0]["message"]["content"]
    try:
        return json.loads(content), None
    except json.JSONDecodeError as e:
        return None, f"{e}: {content[:100]}"


def main():
    print(f"{'note':34} {'kind':11} {'due':18} {'agree?':7} expected")
    print("-" * 104)
    hits = 0
    total = 0
    for note, expect in NOTES:
        obj, err = ask(note)
        if err:
            print(f"{note:34} ERROR  {err}")
            continue
        kind = obj.get("kind", "?")
        due = obj.get("due")
        total += 1
        ok = kind == expect
        hits += ok
        # Show a compact CJK-safe column.
        pad = 34 - sum(2 if ord(c) > 0x2000 else 1 for c in note)
        print(f"{note}{' ' * max(0, pad)} {kind:11} {str(due):18} {'ok' if ok else 'DIFF':7} {expect}")
    print("-" * 104)
    print(f"{hits}/{total} matched the expected box")


if __name__ == "__main__":
    main()

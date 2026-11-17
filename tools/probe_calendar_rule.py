#!/usr/bin/env python3
"""Probe how the current rule treats loose day-words like 今晚 / 明天 / 周五.

The open question: should "今天晚上去买猫粮" be a calendar entry (a date is
named) or a todo (no clock time)? Two candidate rules are compared on the same
inputs so the choice can be made on evidence.
"""
import json
import os
import re
import urllib.request

HEADER = os.path.join(os.path.dirname(__file__), "..", "include", "secrets.h")
KEY = re.search(r'SKY_API_KEY\s+"([^"]+)"', open(HEADER).read()).group(1)

SCHEMA = {
    "type": "json_schema",
    "json_schema": {
        "name": "note_filing",
        "strict": True,
        "schema": {
            "type": "object",
            "properties": {
                "title": {"type": "string"},
                "kind": {"type": "string", "enum": ["calendar", "todo", "note"]},
                "due": {"type": ["string", "null"]},
                "someday": {"type": "boolean"},
                "summary": {"type": "string"},
                "topics": {"type": "array", "items": {"type": "string"}},
            },
            "required": ["title", "kind", "due", "someday", "summary", "topics"],
            "additionalProperties": False,
        },
    },
}

# Rule A: current. calendar requires a specific clock time.
RULE_A = (
    "Today is 2026-11-13 (Friday). Resolve every relative date against today.\n"
    "File a short spoken note using this decision tree.\n"
    "1. Does it require me to DO something?\n"
    "   - yes, and it happens at a fixed clock time -> kind calendar, set due\n"
    "   - yes, but there is no fixed clock time -> kind todo, due null\n"
    "   - no, it is information worth keeping -> kind note, due null\n"
    "2. Set someday true only when this is a want for later.\n"
    "due must be ISO 8601 like 2026-11-14T15:00, or null when there is no fixed time."
)

# Rule C: what the firmware now does. calendar = a day OR a time was named.
# due is date-only when no clock time was spoken (no invented times), and a
# weekday means its nearest occurrence with today counting.
RULE_C = (
    "Today is 2026-11-13 (Friday). Resolve relative dates against today.\n"
    "File a short spoken note using this decision tree.\n"
    "1. Does it require me to DO something?\n"
    "   - yes, and the note names a day or a time (today, tonight, tomorrow, Monday,"
    " the 20th, 3pm) -> kind calendar, set due\n"
    "   - yes, but the note names no day and no time at all -> kind todo, due null\n"
    "   - no, it is information worth keeping -> kind note, due null\n"
    "2. Set someday true only when this is a want for later rather than something to act on soon.\n"
    'due is ISO 8601 in one of exactly two shapes:\n'
    '  - a day was named but no clock time: "2026-11-13" (date only)\n'
    '  - an explicit clock time was named: "2026-11-14T15:00"\n'
    "Never invent a clock time. A vague part of day (tonight, morning, afternoon)"
    " is not a clock time: use the date only.\n"
    "A weekday means its nearest occurrence, and today counts. "
    "title is a short headline in the note's own language. "
    "summary is one sentence. topics is 2 to 5 short tags."
)

CASES = [
    ("今天晚上我要去买猫粮", "今晚 = 时间段"),
    ("今晚八点去买猫粮", "今晚八点 = 固定时刻"),
    ("明天去买猫粮", "明天 = 只有日期"),
    ("买猫粮", "完全没时间"),
    ("周五交季度报告", "周五 = 只有日期"),
    ("明天下午三点开会", "固定时刻"),
    ("有空的时候整理一下书桌", "无时间"),
]


def ask(note, system):
    body = {
        "model": "qwen3.7-plus",
        "messages": [
            {"role": "system", "content": system},
            {"role": "user", "content": note},
        ],
        "response_format": SCHEMA,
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
    return json.loads(payload["choices"][0]["message"]["content"])


def wide(s):
    return sum(3 if ord(c) > 0x2000 else 1 for c in s)


def pad(s, n):
    return s + " " * max(0, n - wide(s))


def main():
    print(pad("note", 30) + pad("ruleC kind/due", 30) + "note")
    print("-" * 100)
    for note, hint in CASES:
        c = ask(note, RULE_C)
        fc = f"{c['kind']}/{c.get('due') or '-'}"
        print(pad(note, 30) + pad(fc, 30) + hint)


if __name__ == "__main__":
    main()

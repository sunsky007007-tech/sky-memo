#!/usr/bin/env python3
"""Check that the extended schema produces useful actions and facts.

The additions only pay off if the model splits a multi-action note into separate
tickable items and keeps facts out of the action list. Probes notes that make
that distinction visible.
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
                "actions": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "properties": {
                            "due": {"type": ["string", "null"]},
                            "action": {"type": "string"},
                        },
                        "required": ["due", "action"],
                        "additionalProperties": False,
                    },
                },
                "facts": {"type": "array", "items": {"type": "string"}},
            },
            "required": ["title", "kind", "due", "someday", "summary", "topics",
                         "actions", "facts"],
            "additionalProperties": False,
        },
    },
}

SYSTEM = (
    "Today is 2026-11-14 (Saturday). Resolve relative dates against today.\n"
    "File a short spoken note using this decision tree.\n"
    "1. Does it require me to DO something?\n"
    "   - yes, and the note names a day or a time -> kind calendar, set due\n"
    "   - yes, but names no day and no time -> kind todo, due null\n"
    "   - no, it is information worth keeping -> kind note, due null\n"
    "2. Set someday true only when this is a want for later.\n"
    "due is ISO 8601, either a date alone or a date with a time, or null.\n"
    "title is a short headline. summary is one sentence. topics is 2 to 5 tags.\n"
    "actions is an array of {due, action} objects. action starts with a verb; "
    "due is ISO or null for undated todos. Empty array when nothing to do.\n"
    "facts is a list of durable statements worth remembering, phrased as plain "
    "statements, not tasks. Empty array when there are none."
)

NOTES = [
    ("明天买牛奶，顺便取快递，然后给妈妈打电话", "3 actions expected"),
    ("下次 CNC 项目要用铣削铝材", "fact, not action"),
    ("这个螺丝是 M3 乘 8，仓库还有两盒", "facts only"),
    ("周五交季度报告", "1 action, calendar"),
    ("感觉这个方案不太行，可能要重做", "no clear action"),
    ("记录一下：公司报销流程是先填单再找张总签字", "fact as procedure"),
]


def ask(note):
    body = {
        "model": "qwen3.7-plus",
        "messages": [
            {"role": "system", "content": SYSTEM},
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


def main():
    for note, hint in NOTES:
        obj = ask(note)
        print(f"\n{note}")
        print(f"  ({hint})")
        print(f"  kind={obj['kind']} due={obj['due']}")
        print(f"  actions={json.dumps(obj['actions'], ensure_ascii=False)}")
        print(f"  facts={json.dumps(obj['facts'], ensure_ascii=False)}")


if __name__ == "__main__":
    main()

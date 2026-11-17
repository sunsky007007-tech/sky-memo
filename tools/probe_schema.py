#!/usr/bin/env python3
"""Check that qwen3.7-plus honours response_format json_schema with strict.

If the API silently ignores the schema, kind could come back as any string and
the firmware would file notes into a box that does not exist. Worth verifying
before building the prompt around it.
"""
import json
import os
import re
import urllib.error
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
    try:
        with urllib.request.urlopen(req, timeout=90) as r:
            return json.load(r), None
    except urllib.error.HTTPError as e:
        return None, f"HTTP {e.code}: {e.read().decode()[:400]}"


SYSTEM = (
    "Today is 2026-11-13 (Friday). Resolve every relative date against today.\n"
    "File a short spoken note using this decision tree:\n"
    "1. Does it require me to DO something?\n"
    "   - yes, and it happens at a fixed time -> kind \"calendar\", set due\n"
    "   - yes, but no fixed time -> kind \"todo\", due null\n"
    "   - no, it is information worth keeping -> kind \"note\", due null\n"
    "2. Set someday true only when the note is a want for later, not something to act on now.\n"
    "due must be ISO 8601 like 2026-11-14T15:00, or null when there is no fixed time."
)

TESTS = [
    ("明天下午三点开会讨论预算", "calendar", "2026-11-14T15:00"),
    ("今晚买猫粮", "todo", None),
    ("记一下这个螺丝是 M3 乘 8", "note", None),
    ("十一月二十号上午十点体检", "calendar", "2026-11-20T10:00"),
    ("仓库货架可以换成滑轨", "note", None),
]


def main():
    print(f"{'note':26} {'kind':9} {'due':18} {'someday':8} verdict")
    print("-" * 86)
    ok = 0
    for note, want_kind, want_due in TESTS:
        payload, err = ask(note, SYSTEM)
        if err:
            print(f"{note}  ERROR {err}")
            continue
        obj = json.loads(payload["choices"][0]["message"]["content"])
        kind = obj.get("kind")
        due = obj.get("due")
        someday = obj.get("someday")
        good = kind == want_kind and (due == want_due or (want_due is None and due is None))
        ok += good
        print(f"{note:26} {kind:9} {str(due):18} {str(someday):8} {'ok' if good else 'DIFF want ' + str(want_kind)}")
    print("-" * 86)
    print(f"{ok}/{len(TESTS)} schema-conforming and correctly filed")


if __name__ == "__main__":
    main()

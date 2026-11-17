#!/usr/bin/env python3
"""Probe how stable the current `kind` taxonomy is on ambiguous notes.

Runs the exact system prompt from src/cloud.cpp against a set of sentences
whose category is genuinely arguable, then prints what came back. Boundary
cases are what decide whether a taxonomy is usable.
"""
import json
import os
import re
import sys
import urllib.request

HEADER = os.path.join(os.path.dirname(__file__), "..", "include", "secrets.h")
KEY = re.search(r'SKY_API_KEY\s+"([^"]+)"', open(HEADER).read()).group(1)

SYSTEM = (
    "You turn a short spoken note into structured JSON. "
    "Reply with a single JSON object and nothing else. Fields: "
    "title (short headline, same language as the note), "
    "summary (one sentence), "
    "kind (one of task, idea, event, reference, log), "
    "topics (array of 2 to 5 short tags), "
    "actions (array of imperative next steps, may be empty), "
    "facts (array of durable facts worth remembering, may be empty)."
)

NOTES = [
    ("明天下午三点开会讨论预算", "task? event?"),
    ("今晚买猫粮", "task"),
    ("仓库货架可以换成滑轨", "idea? task?"),
    ("记一下这个螺丝是 M3 乘 8", "reference? log?"),
    ("今天测试了一下录音功能", "log"),
    ("下周找时间把固件更新了", "task (vague time)"),
    ("周五交季度报告", "task? event?"),
    ("这个项目感觉要延期", "log? idea?"),
    ("提醒我出门带钥匙", "task"),
    ("上次那家店的牛肉面很好吃", "log? reference?"),
]


def ask(note):
    body = {
        "model": "qwen3.7-plus",
        "messages": [
            {"role": "system", "content": SYSTEM},
            {"role": "user", "content": "Turn this note into JSON:\n" + note},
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
        return None, f"{e}: {content[:120]}"


def main():
    print(f"{'note':28} {'kind':10} {'topics':34} expectation")
    print("-" * 100)
    for note, expect in NOTES:
        obj, err = ask(note)
        if err:
            print(f"{note:28} ERROR      {err}")
            continue
        kind = obj.get("kind", "?")
        topics = ",".join(obj.get("topics", []))
        print(f"{note:28} {kind:10} {topics:34} {expect}")


if __name__ == "__main__":
    main()

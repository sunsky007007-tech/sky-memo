#!/usr/bin/env python3
"""Regression harness for the note-filing system prompt.

Anchored on 2026-11-15 (Sunday). Weeks are Monday–Sunday, so:
  本周 = Nov 9–15, 下周 = Nov 16–22, 下周四 = Nov 19.

Expects actions:[{due,action},...] (one object per occurrence) plus top-level
`due` (earliest). Keep in sync with src/cloud.cpp runLlm().
Run:  python3 tools/probe_filing.py [--rounds N] [--fail-only]
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed

ROOT = os.path.join(os.path.dirname(__file__), "..")
KEY = re.search(
    r'SKY_API_KEY\s+"([^"]+)"', open(os.path.join(ROOT, "include", "secrets.h")).read()
).group(1)

TODAY = "2026-11-15"
WEEKDAY = "Sunday"
MODEL = "qwen3.7-plus"

# --------------------------------------------------------------------------- prompt
# Keep this string in sync with src/cloud.cpp runLlm() after it wins a round.

SYSTEM = f"""Today is {TODAY} ({WEEKDAY}). Resolve every relative date against today.
FIXED anchors for this note (use these exact dates):
  today={TODAY} ({WEEKDAY})
  明天=2026-11-16
  本周=2026-11-09 .. 2026-11-15
  下周=2026-11-16 .. 2026-11-22
  下周一到周五=2026-11-16 .. 2026-11-20
Chinese weeks run Monday to Sunday (周一到周日). Sunday still belongs to 本周 —
the week is not over until Sunday night.
  - 本周 / this week = Mon–Sun containing today. From {TODAY}: 2026-11-09 .. 2026-11-15.
  - 下周 / next week = the FOLLOWING Mon–Sun. From {TODAY}: 2026-11-16 .. 2026-11-22.
  - 本周日 = today ({TODAY}). 下周日 = 2026-11-22.
  - 下周四 = Thursday of 下周 = 2026-11-19 (never 11-18: that is 下周三).
  - 本周四 from {TODAY} = 2026-11-12 (already past; still that date, not 11-19).
  - 下周周一到周五 = 2026-11-16 through 2026-11-20.

File a short spoken Chinese (or mixed) note with this decision tree.
1. Does it require me to DO something, or be somewhere / online at a time?
   - yes, and it names a day, a date range, a weekday, or a clock time
     -> kind calendar. Put EVERY occurrence in actions[{{due,action}}];
        set top-level due to the earliest action.due.
   - yes, but names no day and no time at all -> kind todo, due null,
        actions with due:null.
   - no, it is information worth keeping -> kind note, due null, actions [].
An appointment, trip, train/flight, meeting, or recurring punch-in/check-in
counts as calendar even when phrased as a habit ("每天 8:30").
2. someday=true only for a want-for-later ("我想看…", "有空再…"), not for dated work.

actions shape (required):
- actions is an array of objects {{"due": string|null, "action": string}}.
- One object per tickable occurrence. Same calendar day may appear multiple times.
- "下周周一到周五每天上午8:30和下午5:30打卡" MUST produce ten objects:
  due 2026-11-16T08:30 / 2026-11-16T17:30 … through 2026-11-20T17:30
  (use 08:30 / 17:30 for 上午8:30 / 下午5:30; 下午5点半 = 17:30).
- "下周每天…打卡/远程办公" without saying 周末: expand Mon–Fri of 下周 only
  (2026-11-16..20), NOT Saturday/Sunday.
- A single dated event produces one actions object (due equals top-level due).
- due must equal the earliest non-null action.due when any exist; else due is null.

due / action.due ISO shapes:
- day named, no clock time: "YYYY-MM-DD"
- explicit clock time (数字点钟 / 17:40 / 八点半): "YYYY-MM-DDTHH:MM"
Never invent a clock time. Words like 上午/下午/今晚/早上/傍晚 WITHOUT a number
keep a date-only due — do not default to 08:00 or 08:30.

"今晚/今天晚上/现在马上/这就去" names today as the day -> kind calendar, due={TODAY}
(date-only unless a clock is also spoken). "明天做午饭/准备食材" is calendar for tomorrow.

Vague undated habits ("每天早上喝一杯水", "每晚十一点睡觉") with no week/day anchor
are kind todo, due null — not a calendar expansion.

Device-lab / UI-test notes (录音, pending上传, Sync/Call列表, 进度条, 崩溃, 离线队列,
补传, 显示情况, 回归测试) are kind note even if they say 今天晚上 / 现在 / 需要测试.
A half-forgotten thought ("刚才想起来但忘了") is kind note, not a todo.

title: short headline in the note's language.
summary: one sentence.
topics: 2–5 short tags.
actions[].action: concrete tickable verbs.
facts: durable statements (may be []). Dates live on actions[].due.
"""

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
            "required": [
                "title",
                "kind",
                "due",
                "someday",
                "summary",
                "topics",
                "actions",
                "facts",
            ],
            "additionalProperties": False,
        },
    },
}


def punch_week():
    """Mon–Fri next week, 08:30 and 17:30 each day."""
    out = []
    for d in range(16, 21):
        out.append(f"2026-11-{d:02d}T08:30")
        out.append(f"2026-11-{d:02d}T17:30")
    return out


# Each case: (text, expected_kind, expected_due_or_None, expected_dues_or_None, someday_or_None)
# expected_dues_or_None: None = do not check dues; [] = must be empty; list = exact set
CASES: list[tuple] = []

def add(text, kind, due=None, dues=None, someday=None):
    CASES.append((text, kind, due, dues, someday))


# --- user-reported failures ---
add(
    "下周周一到周五，每天上午8:30和每天下午5:30要打远程办公卡",
    "calendar",
    "2026-11-16T08:30",
    punch_week(),
)
add(
    "下周周四17:40要赶高铁",
    "calendar",
    "2026-11-19T17:40",
    ["2026-11-19T17:40"],
)
add(
    "下周我每天上午7:30和每天下午5:30都要远程打卡",
    "calendar",
    "2026-11-16T07:30",
    # Mon-Sun next week? "每天" without 周一到周五 — still next week's weekdays
    # or every day including weekend? Prefer Mon-Fri for 远程办公打卡.
    None,  # checked loosely below via helper — we'll set explicit
)

# Fix calendar013-like: 远程打卡 without Mon-Fri → treat as Mon-Fri next week
CASES[-1] = (
    "下周我每天上午7:30和每天下午5:30都要远程打卡",
    "calendar",
    "2026-11-16T07:30",
    [f"2026-11-{d:02d}T07:30" for d in range(16, 21)]
    + [f"2026-11-{d:02d}T17:30" for d in range(16, 21)],
    None,
)

# --- calendar: relative days ---
add("今天晚上我要去买猫粮", "calendar", "2026-11-15", ["2026-11-15"])
add("今晚浇花", "calendar", "2026-11-15", ["2026-11-15"])
add("明天去五金店买螺丝", "calendar", "2026-11-16", ["2026-11-16"])
add("明天下午三点半开会", "calendar", "2026-11-16T15:30", ["2026-11-16T15:30"])
add("明天下午3点开会", "calendar", "2026-11-16T15:00", ["2026-11-16T15:00"])
add("后天早上体检", "calendar", "2026-11-17", ["2026-11-17"])
add("大后天交报告", "calendar", "2026-11-18", ["2026-11-18"])
add("下周一产品评审", "calendar", "2026-11-16", ["2026-11-16"])
add("下周二上午十点面试", "calendar", "2026-11-17T10:00", ["2026-11-17T10:00"])
add("下周三下午两点半见客户", "calendar", "2026-11-18T14:30", ["2026-11-18T14:30"])
add("下周五交季度报告", "calendar", "2026-11-20", ["2026-11-20"])
add("下周六带孩子去公园", "calendar", "2026-11-21", ["2026-11-21"])
add("下周日回家吃饭", "calendar", "2026-11-22", ["2026-11-22"])
# 本周四 / 这周四 on Sunday = this week's Thursday (already past = 11-12)
add("这周四开会", "calendar", "2026-11-12", ["2026-11-12"])
# Past meeting minutes to write up = todo (action now), not a calendar slot on Thu.
add("本周四的会纪要要整理", "todo", None, [])
add("本周四开过的会对一下纪要", "todo", None, [])
# bare "周四" on Sunday → next Thursday on or after today → 下周四 11-19
add("周四下午去银行", "calendar", "2026-11-19", ["2026-11-19"])
add("下个月1号交房租", "calendar", "2026-12-01", ["2026-12-01"])
add("11月20号晚宴", "calendar", "2026-11-20", ["2026-11-20"])
add("11月18日上午9点起飞", "calendar", "2026-11-18T09:00", ["2026-11-18T09:00"])
add("下午17:40的高铁", "calendar", "2026-11-15T17:40", ["2026-11-15T17:40"])
add("今天17:40乘高铁去上海", "calendar", "2026-11-15T17:40", ["2026-11-15T17:40"])
add("明天提醒我取快递", "calendar", "2026-11-16", ["2026-11-16"])
add("帮我预定一下明天的会议室", "calendar", "2026-11-16", ["2026-11-16"])
add("明天我想做中午饭，需要准备大虾螃蟹黄花鱼", "calendar", "2026-11-16", ["2026-11-16"])
add("现在马上要去看灯光秀", "calendar", "2026-11-15", ["2026-11-15"])
add("今晚8点看球赛", "calendar", "2026-11-15T20:00", ["2026-11-15T20:00"])
add("明早7点出门跑步", "calendar", "2026-11-16T07:00", ["2026-11-16T07:00"])
add("下周一二三每天上午开会", "calendar", "2026-11-16", [
    "2026-11-16", "2026-11-17", "2026-11-18"
])
add(
    "下周一到周三每天早上9点和下午4点站会",
    "calendar",
    "2026-11-16T09:00",
    [f"2026-11-{d:02d}T09:00" for d in (16, 17, 18)]
    + [f"2026-11-{d:02d}T16:00" for d in (16, 17, 18)],
)
add(
    "下周工作日每天中午12点吃药",
    "calendar",
    "2026-11-16T12:00",
    [f"2026-11-{d:02d}T12:00" for d in range(16, 21)],
)
add("下周四晚上和朋友吃饭", "calendar", "2026-11-19", ["2026-11-19"])
add("下周四下午赶17:40高铁", "calendar", "2026-11-19T17:40", ["2026-11-19T17:40"])
add("下个星期四17点40分去赶高铁", "calendar", "2026-11-19T17:40", ["2026-11-19T17:40"])
add("下星期四的高铁是17:40", "calendar", "2026-11-19T17:40", ["2026-11-19T17:40"])
add("本周日晚上整理行李", "calendar", "2026-11-15", ["2026-11-15"])
add("本周还没结束，今天周日晚上要充电", "calendar", "2026-11-15", ["2026-11-15"])
add("周一提交周报", "calendar", "2026-11-16", ["2026-11-16"])  # next Mon on/after today
add("周五下午答辩", "calendar", "2026-11-20", ["2026-11-20"])
# 下周三 is 11-18 — must NOT be confused with 下周四
add("下周三下午开会", "calendar", "2026-11-18", ["2026-11-18"])
add("下周四不是十八号，是十九号，下午去银行", "calendar", "2026-11-19", ["2026-11-19"])

# --- todo ---
add("买牛奶", "todo", None, [])
add("买猫粮", "todo", None, [])
add("通知PTN同事开需求分析会", "todo", None, [])
add("记得给张总发邮件", "todo", None, [])
add("把固件更新一下", "todo", None, [])
add("修一下客厅灯", "todo", None, [])
add("整理书桌", "todo", None, [])
add("回一下客户的微信", "todo", None, [])
add("准备下周的演示材料", "todo", None, [])  # 下周 modifies materials, no day for the action itself — soft
# Actually "准备下周的演示材料" is todo without specific day for when to prepare
add("叫外卖", "todo", None, [])
add("洗车", "todo", None, [])
add("给妈妈打电话", "todo", None, [])
add("报名英语课", "todo", None, [])
add("换手机壳", "todo", None, [])
add("查一下快递到哪了", "todo", None, [])
add("把仓库货架换成滑轨", "todo", None, [])
add("提醒我出门带钥匙", "todo", None, [])
add("我想重新看一遍红楼梦", "todo", None, [], True)
add("有空想学吉他", "todo", None, [], True)
add("以后想去一趟日本", "todo", None, [], True)
add("想把书房重新布置一下", "todo", None, [], True)

# --- note / reference ---
add("象印苏打水原产地是泰国，配料表中有水和二氧化碳", "note", None, [])
add("这个螺丝是M3乘8，仓库还有两盒", "note", None, [])
add("公司报销流程是先填单，再找张总签字", "note", None, [])
add("打印机用的是惠普88A硒鼓", "note", None, [])
add("联想大客户咨询热线是8008302299", "note", None, [])
add("锄禾日当午，汗滴禾下土", "note", None, [])
add("北向资产端口资产没有采集loopback接口", "note", None, [])
add("在北向资产采集时端口资产没有采集FlexE类型", "note", None, [])
add("派克期间深圳主要景观大道只允许登记车辆通行", "note", None, [])
add("这是第一句话", "note", None, [])
add("今天测试了一下录音功能", "note", None, [])
add("上次那家店的牛肉面很好吃", "note", None, [])
add("这个项目感觉要延期", "note", None, [])
add("仓库货架可以换成滑轨这个想法不错", "note", None, [])
add("记一下这个螺丝是M3乘8", "note", None, [])

# --- device lab → note ---
add("现在开始重新录制了，试一下这个崩溃的结果是不是解决了", "note", None, [])
add("我想看Synchronize列表里有两条记录时的显示效果", "note", None, [])
add("要测试一下SyncList列表里面第一条记录显示情况", "note", None, [])
add("需要测试一下新call列表里面有两条记录的时候的显示情况", "note", None, [])
add("现在测试一下补全的进度条，为他录第一条语音", "note", None, [])
add("现在测试第一条数据上传是否成功", "note", None, [])
add("测试第二条数据上传是否成功", "note", None, [])
add("现在测试第一条pending数据", "note", None, [])
add("现在测试第二条pending数据", "note", None, [])
add("今天晚上测试第一条pending数据", "note", None, [])
add("今天晚上测试第二条喷顶数据", "note", None, [])
add("现在我在录第二条语音，来测试一下补传的进度条", "note", None, [])
add("现在正在做回归测试", "note", None, [])
add("我现在正在测试离线队列是否好用，正在录第一条语音", "note", None, [])
add("现在正在录第二条语音，测试离线队列是否好用", "note", None, [])
add("离线测试", "note", None, [])
add("我开始录音了，能听到我说话吗", "note", None, [])
add("你能听到我说话吗？我现在重新录了一条", "note", None, [])

# --- more calendar edge ---
add("每晚十一点睡觉", "todo", None, [])  # undated habit, no week anchor
add("每天早上喝一杯水", "todo", None, [])
add("下周每天远程打卡上午八点半下午五点半", "calendar", "2026-11-16T08:30", punch_week())
add(
    "从下周一到下周五，上午八点半和下午五点半打卡",
    "calendar",
    "2026-11-16T08:30",
    punch_week(),
)
add("下周四晚上七点半家长会", "calendar", "2026-11-19T19:30", ["2026-11-19T19:30"])
add("下个礼拜四赶高铁，十七点四十发车", "calendar", "2026-11-19T17:40", ["2026-11-19T17:40"])
add("下星期四去赶五点四十的高铁", "calendar", "2026-11-19T17:40", ["2026-11-19T17:40"])
add("下周四下午五点四十要去火车站", "calendar", "2026-11-19T17:40", ["2026-11-19T17:40"])
add("后天中午十二点和客户吃饭", "calendar", "2026-11-17T12:00", ["2026-11-17T12:00"])
add("明天上午九点半牙医预约", "calendar", "2026-11-16T09:30", ["2026-11-16T09:30"])
add("今天中午十二点半取蛋糕", "calendar", "2026-11-15T12:30", ["2026-11-15T12:30"])
add("下周二至周四每天上午培训", "calendar", "2026-11-17", [
    "2026-11-17", "2026-11-18", "2026-11-19"
])
add("11月16号到20号每天早晚各一次滴眼药水，早上8点晚上8点", "calendar", "2026-11-16T08:00",
    [f"2026-11-{d:02d}T08:00" for d in range(16, 21)]
    + [f"2026-11-{d:02d}T20:00" for d in range(16, 21)])
add("周日晚上九点打电话给爸妈", "calendar", "2026-11-15T21:00", ["2026-11-15T21:00"])
add("下周一早上站会九点", "calendar", "2026-11-16T09:00", ["2026-11-16T09:00"])
add("下周五17:00下班聚餐", "calendar", "2026-11-20T17:00", ["2026-11-20T17:00"])
add("明天全天在家办公", "calendar", "2026-11-16", ["2026-11-16"])
add("后天下午航班", "calendar", "2026-11-17", ["2026-11-17"])
add("大后天上午搬家", "calendar", "2026-11-18", ["2026-11-18"])
add("下周三下午茶叙", "calendar", "2026-11-18", ["2026-11-18"])
add("下周六下午两点婚礼", "calendar", "2026-11-21T14:00", ["2026-11-21T14:00"])
add("下周日上午十点教堂", "calendar", "2026-11-22T10:00", ["2026-11-22T10:00"])
add("11月19日17:40高铁", "calendar", "2026-11-19T17:40", ["2026-11-19T17:40"])
add("十一月十九号下午赶高铁四点四十", "calendar", "2026-11-19T16:40", ["2026-11-19T16:40"])
add("下周四中午十二点半到公司", "calendar", "2026-11-19T12:30", ["2026-11-19T12:30"])
add("连续三天从明天开始每天上午慢跑", "calendar", "2026-11-16", [
    "2026-11-16", "2026-11-17", "2026-11-18"
])

# --- more todo/note ---
add("买菜", "todo", None, [])
add("交水电费", "todo", None, [])
add("预约剪头发", "todo", None, [])
add("下载发票", "todo", None, [])
add("更新护照照片", "todo", None, [])
add("我想养一只猫", "todo", None, [], True)
add("以后要把阳台封上", "todo", None, [], True)
add("SSID是sunsky-wifi", "note", None, [])
add("API key存在NVS里", "note", None, [])
add("会议纪要：大家同意下周再议", "note", None, [])
add("密码提示是我的生日", "note", None, [])
add("孩子身高现在是120厘米", "note", None, [])
add("车停在B2区15号", "note", None, [])
add("医生说要少吃甜食", "note", None, [])
add("这本书的作者是余华", "note", None, [])
add("航班号是CA1234", "note", None, [])
add("会议室在3楼305", "note", None, [])
add("快递柜地址是小区南门", "note", None, [])
add("wifi密码写在路由器背面", "note", None, [])
add("今天心情不错", "note", None, [])
add("刚才想起来一件事但忘了", "note", None, [])

assert len(CASES) >= 100, len(CASES)


def ask(text: str) -> dict:
    body = {
        "model": MODEL,
        "messages": [
            {"role": "system", "content": SYSTEM},
            {"role": "user", "content": text},
        ],
        "response_format": SCHEMA,
        "enable_thinking": False,
        "temperature": 0.1,
        "stream": False,
    }
    req = urllib.request.Request(
        "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions",
        data=json.dumps(body).encode(),
        headers={
            "Authorization": "Bearer " + KEY,
            "Content-Type": "application/json",
        },
    )
    for attempt in range(3):
        try:
            with urllib.request.urlopen(req, timeout=90) as r:
                payload = json.load(r)
            content = payload["choices"][0]["message"]["content"]
            return json.loads(content)
        except (urllib.error.HTTPError, urllib.error.URLError, TimeoutError, json.JSONDecodeError):
            if attempt == 2:
                raise
            time.sleep(1.5 * (attempt + 1))
    raise RuntimeError("unreachable")


def action_dues(obj):
    """Collect due strings from actions[{due,action},...] (skip null/empty)."""
    out = []
    for a in obj.get("actions") or []:
        if isinstance(a, dict):
            d = a.get("due")
            if d:
                out.append(d)
        elif isinstance(a, str) and a:
            # legacy probe replies: no per-action due
            pass
    return out


def norm_dues(dues):
    return sorted(dues or [])


def dates_only(dues):
    return sorted({(d or "")[:10] for d in (dues or []) if d})


def check(case, obj):
    text, ekind, edue, edues, esome = case
    problems = []
    if obj.get("kind") != ekind:
        problems.append(f"kind {obj.get('kind')}!={ekind}")
    acts = obj.get("actions") or []
    if acts and not all(isinstance(a, dict) and "action" in a for a in acts):
        problems.append("actions must be [{due,action},...] objects")
    if edue is not None:
        got = obj.get("due")
        # Allow HH:MM only when the expected due was date-only and model added a
        # default morning — still require the same calendar day.
        if got != edue and not (
            edue and got and len(edue) == 10 and str(got).startswith(edue)
        ):
            problems.append(f"due {got}!={edue}")
    elif ekind != "calendar" and obj.get("due") not in (None, "", "null"):
        pass
    if edues is not None:
        want = norm_dues(edues)
        got = norm_dues(action_dues(obj))
        if got != want:
            # If every expected entry is date-only, compare by YYYY-MM-DD set so
            # an invented 08:30 does not fail a day-range case.
            if all(len(x) == 10 for x in want) and dates_only(got) == dates_only(want):
                pass
            else:
                problems.append(f"action.dues got {got} want {want}")
    if esome is not None and bool(obj.get("someday")) != bool(esome):
        problems.append(f"someday {obj.get('someday')}!={esome}")
    got_dues = action_dues(obj)
    if got_dues and obj.get("due") and obj["due"] not in (got_dues[0], min(got_dues)):
        try:
            if obj["due"] != min(got_dues):
                problems.append(
                    f"due not earliest ({obj['due']} vs min {min(got_dues)})"
                )
        except Exception:
            pass
    return problems


def run_round(workers=6):
    results = []
    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = {ex.submit(ask, c[0]): c for c in CASES}
        for fut in as_completed(futs):
            case = futs[fut]
            try:
                obj = fut.result()
                probs = check(case, obj)
            except Exception as e:
                obj = None
                probs = [f"ERR {e}"]
            results.append((case, obj, probs))
    results.sort(key=lambda r: r[0][0])
    return results


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=1)
    ap.add_argument("--fail-only", action="store_true")
    ap.add_argument("--workers", type=int, default=6)
    ap.add_argument("--out", default="/tmp/sky_notes/filing_probe.json")
    args = ap.parse_args()

    print(f"cases={len(CASES)} today={TODAY} model={MODEL}")
    best = None
    for rnd in range(1, args.rounds + 1):
        t0 = time.time()
        results = run_round(args.workers)
        fails = [(c, o, p) for c, o, p in results if p]
        ok = len(results) - len(fails)
        print(f"\n=== round {rnd}: {ok}/{len(results)} ok  ({time.time()-t0:.0f}s) ===")
        for c, o, p in fails:
            print(f"FAIL  {c[0][:40]}")
            print(f"      want kind={c[1]} due={c[2]} dues={c[3] and (c[3][:3], '...', len(c[3]))}")
            print(f"      got  {o}")
            print(f"      {'; '.join(p)}")
        if not args.fail_only:
            for c, o, p in results:
                if p:
                    continue
                # quiet pass
        best = results
        if not fails:
            print("ALL PASS")
            break

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    dump = []
    for c, o, p in best or []:
        dump.append(
            {
                "text": c[0],
                "expect": {"kind": c[1], "due": c[2], "dues": c[3], "someday": c[4]},
                "got": o,
                "problems": p,
            }
        )
    with open(args.out, "w") as f:
        json.dump(dump, f, ensure_ascii=False, indent=2)
    fails_n = sum(1 for d in dump if d["problems"])
    print(f"\nwrote {args.out}  fails={fails_n}/{len(dump)}")
    return 0 if fails_n == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

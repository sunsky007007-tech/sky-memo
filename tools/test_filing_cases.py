#!/usr/bin/env python3
"""Runs docs/归档测试用例.md scenarios against the real filing request.

The system prompt and json_schema are taken from src/cloud.cpp (FILING raw
string and the response_format literal), so what is tested is what the
firmware sends. The lead-in lines and anchors are rebuilt the same way
runLlm() does for a note that has a recording day (reprocess path).

Usage: python3 tools/test_filing_cases.py [--rounds N] [--only 1,2,3] [--out file.json]
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
CLOUD = open(os.path.join(ROOT, "src", "cloud.cpp"), encoding="utf-8").read()
KEY = re.search(r'SKY_API_KEY\s+"([^"]+)"',
                open(os.path.join(ROOT, "include", "secrets.h")).read()).group(1)
BASE = re.search(r'#define SKY_API_BASE "([^"]+)"',
                 open(os.path.join(ROOT, "include", "config.h")).read()).group(1)
MODEL = re.search(r'kLlmModel = "([^"]+)"',
                  open(os.path.join(ROOT, "include", "config.h")).read()).group(1)

FILING = re.search(r'R"FILING\((.*?)\)FILING"', CLOUD, re.S).group(1).replace("\r", "")


def schema_from_cpp():
    start = CLOUD.index('body += "\\"response_format\\"')
    end = CLOUD.index('additionalProperties\\":false}}},";', start)
    end = CLOUD.index("\n", end)
    chunk = CLOUD[start:end]
    lits = re.findall(r'"((?:[^"\\]|\\.)*)"', chunk)
    text = "".join(json.loads('"' + s + '"') for s in lits)
    return json.loads("{" + text.rstrip(",") + "}")


RESPONSE_FORMAT = schema_from_cpp()["response_format"]
assert RESPONSE_FORMAT["json_schema"]["name"] == "note_filing"


def anchors(iso10):
    d = dt.date.fromisoformat(iso10)
    mon = d - dt.timedelta(days=d.weekday())
    f = lambda x: x.isoformat()
    return dict(
        wd=d.strftime("%A"), tom=f(d + dt.timedelta(days=1)), wmon=f(mon),
        wsun=f(mon + dt.timedelta(days=6)), nmon=f(mon + dt.timedelta(days=7)),
        nsun=f(mon + dt.timedelta(days=13)), nfri=f(mon + dt.timedelta(days=11)))


def system_prompt(created):
    day, hm = created[:10], created[11:16]
    a = anchors(day)
    s = (f"The note was recorded on {day} at {hm}. That recording calendar day IS \"today\" "
         "for this filing. Resolve 今天/明天/本周/下周 and every other relative date ONLY "
         "against that day. Do NOT use the device's wall-clock day, even if mentioned elsewhere.\n")
    s += ("FIXED anchors for this note (use these exact dates):\n"
          f"  today={day} ({a['wd']})\n  明天={a['tom']}\n  本周={a['wmon']} .. {a['wsun']}\n"
          f"  下周={a['nmon']} .. {a['nsun']}\n  下周一到周五={a['nmon']} .. {a['nfri']}\n")
    for label, mon in (("本周各天", a["wmon"]), ("下周各天", a["nmon"])):
        m = dt.date.fromisoformat(mon)
        names = "周一 周二 周三 周四 周五 周六 周日".split()
        s += f"  {label}: " + " ".join(
            f"{names[i]}={(m + dt.timedelta(days=i)).isoformat()}" for i in range(7)) + "\n"
    d0 = dt.date.fromisoformat(day)
    cn = "周一 周二 周三 周四 周五 周六 周日".split()
    s += "  从录音当天起的14天: " + " ".join(
        f"{(d0 + dt.timedelta(days=i)).isoformat()}={cn[(d0 + dt.timedelta(days=i)).weekday()]}"
        for i in range(14)) + "\n"
    s += ("Chinese weeks run Monday to Sunday (周一到周日). Sunday still belongs to 本周 -- "
          "the week is not over until Sunday night.\n"
          "  - 本周 / this week = Mon-Sun containing today.\n"
          "  - 下周 / next week = the FOLLOWING Mon-Sun (the Monday after this week's Sunday).\n"
          "  - On Sunday, 下周一 is TOMORROW (the next calendar Monday), never a week later. "
          "Use the FIXED anchors above; do not recompute the week.\n"
          "  - 本周日 = Sunday of this week. 下周日 = Sunday of next week.\n"
          "  - 下周四 = Thursday of next week (the day after 下周三).\n"
          "  - 本周四 / 这周四 = Thursday of THIS Mon-Sun week, even when today is Sunday and "
          "that Thursday is already past.\n"
          "  - 下周周一到周五 = Mon-Fri of next week.\n")
    return s + FILING


def call(text, created, tries=4):
    body = {
        "model": MODEL,
        "messages": [{"role": "system", "content": system_prompt(created)},
                     {"role": "user", "content": text}],
        "response_format": RESPONSE_FORMAT,
        "enable_thinking": False, "temperature": 0.2, "stream": False,
    }
    data = json.dumps(body, ensure_ascii=False).encode("utf-8")
    err = None
    for i in range(tries):
        req = urllib.request.Request(
            BASE + "/chat/completions", data=data,
            headers={"Authorization": "Bearer " + KEY, "Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=90) as r:
                j = json.loads(r.read())
            return json.loads(j["choices"][0]["message"]["content"]), None
        except urllib.error.HTTPError as e:
            err = f"http {e.code}: {e.read()[:200]!r}"
        except Exception as e:  # noqa: BLE001
            err = repr(e)
        time.sleep(2 + 3 * i)
    return None, err


# ----------------------------------------------------------------- helpers

def norm_rule(r):
    parts = [p for p in r.strip().split(";") if p]
    out = []
    for p in parts:
        k, _, v = p.partition("=")
        k = k.upper()
        if k == "UNTIL":
            v = v.replace("-", "")[:8]
        out.append(f"{k}={v.upper()}")
    return ";".join(sorted(out))


def rule_set(t):
    return {norm_rule(r) for r in t["rrule_set"]}


def R(*s):
    return {norm_rule(x) for x in s}


WD5 = "MO,TU,WE,TH,FR"
F = lambda *a: [x for x in a if x]


def date_only(t, d):
    return F(None if t["dtstart"] == d else f"dtstart={t['dtstart']!r} 期望只写日期 {d}")


def dts(t, v):
    got = (t["dtstart"] or "")[:16]
    return F(None if got == v[:16] else f"dtstart={t['dtstart']!r} 期望 {v}")


def dts_any(t, *vs):
    got = (t["dtstart"] or "")[:16]
    return F(None if got in [v[:16] for v in vs] else f"dtstart={t['dtstart']!r} 期望之一 {vs}")


def dt_null(t):
    return F(None if t["dtstart"] is None else f"dtstart={t['dtstart']!r} 期望 null")


def rules_eq(t, *want):
    got = rule_set(t)
    return F(None if got == R(*want) else f"rrule_set={t['rrule_set']} 期望 {list(want)}")


def rules_empty(t):
    return F(None if t["rrule_set"] == [] else f"rrule_set={t['rrule_set']} 期望 []")


def rf(t, v):
    return F(None if t["repeat_from"] == v else f"repeat_from={t['repeat_from']!r} 期望 {v!r}")


def tm(t, allday=None, fuzzy="skip", dur="skip"):
    m = t["time_meta"]
    out = []
    if allday is not None and m["is_all_day"] != allday:
        out.append(f"is_all_day={m['is_all_day']} 期望 {allday}")
    if fuzzy != "skip" and m["fuzzy_period"] != fuzzy:
        out.append(f"fuzzy_period={m['fuzzy_period']!r} 期望 {fuzzy!r}")
    if dur != "skip" and m["duration_minutes"] != dur:
        out.append(f"duration_minutes={m['duration_minutes']!r} 期望 {dur!r}")
    return out


def hp(t, v):
    got = t["exceptions"]["holiday_policy"]
    return F(None if got == v else f"holiday_policy={got!r} 期望 {v!r}")


def kind(o, k):
    return F(None if o["kind"] == k else f"kind={o['kind']!r} 期望 {k!r}")


def ntasks(o, n):
    return F(None if len(o["tasks"]) == n else f"tasks 数量 {len(o['tasks'])} 期望 {n}")


def no_byhour(t):
    return F("规则里不应有 BYHOUR/BYMINUTE" if any("BYHOUR" in r or "BYMINUTE" in r
                                                      for r in t["rrule_set"]) else None)


def first(o):
    return o["tasks"][0]


def one(o, *checks_for_task, k="calendar"):
    """kind + exactly one task + the given checks (callables on task)."""
    f = kind(o, k) + ntasks(o, 1)
    if f:
        return f
    t = first(o)
    for c in checks_for_task:
        f += c(t)
    return f


def mk(*fns):
    return lambda t: sum((fn(t) for fn in fns), [])


# ------------------------------------------------------------------ cases
D = "2026-11-26T09:00:00"
SUN = "2026-11-29T09:00:00"

CASES = {}


def case(n, text, check, created=D):
    CASES[n] = (text, created, check)


case(1, "12月20号下午两点去医院复查。", lambda o: one(o, lambda t: dts(t, "2026-12-20T14:00:00"),
                                                      rules_empty, lambda t: rf(t, None)))
case(2, "周五上午把方案交了。", lambda o: one(o, lambda t: date_only(t, "2026-11-27"),
                                              lambda t: tm(t, fuzzy="MORNING"), no_byhour))


def c3(o):
    f = kind(o, "calendar")
    blob = json.dumps(o, ensure_ascii=False)
    if "12-03" in blob or "20261203" in blob:
        f.append("出现 12-03")
    if not o["tasks"]:
        return f + ["无 task"]
    if not any((t["dtstart"] or "").startswith("2026-11-30") for t in o["tasks"]):
        f.append("没有 dtstart 2026-11-30")
    for t in o["tasks"]:
        for r in t["rrule_set"]:
            m = re.search(r"COUNT=(\d+)", r)
            if m and int(m.group(1)) > 3:
                f.append(f"COUNT={m.group(1)} 超出 3 天")
            u = re.search(r"UNTIL=([\d-]+)", r)
            if u and u.group(1).replace("-", "")[:8] > "20261202":
                f.append(f"UNTIL={u.group(1)} 超出 12-02")
    covered = (len(o["tasks"]) >= 3 or any(
        ("COUNT=3" in r or "UNTIL=20261202" in norm_rule(r)) for t in o["tasks"] for r in t["rrule_set"]))
    if not covered:
        f.append("没有体现 11-30 至 12-02 三天范围（不是 COUNT=3 / UNTIL=12-02 / 三条 task）")
    return f


case(3, "下周一到周三都在客户那里。", c3)
case(4, "今晚八点看电影。", lambda o: one(o, lambda t: dts(t, "2026-11-26T20:00:00"),
                                          lambda t: tm(t, allday=False)))
case(5, "记得买猫粮。", lambda o: one(o, dt_null, rules_empty, k="todo") + F(None if o["someday"] is False else "someday 应为 false"))
case(6, "记得买猫粮，还得给车加油。", lambda o: kind(o, "todo") + ntasks(o, 2) +
     sum((dt_null(t) for t in o["tasks"]), []))
for n, s in [(7, "备用钥匙放在门口鞋架第二层。"), (8, "路由器密码是 sky2026。"), (9, "客户要求方案不能超过十页。")]:
    case(n, s, lambda o: kind(o, "note") + ntasks(o, 0) + F(None if o["facts"] else "facts 为空"))
case(10, "以后有空想学书法。", lambda o: one(o, dt_null, k="todo") + F(None if o["someday"] is True else "someday 应为 true"))
case(11, "下周五交房租。", lambda o: one(o, lambda t: date_only(t, "2026-12-04"),
                                        lambda t: tm(t, allday=True)) + F(None if o["someday"] is False else "someday 应为 false"))


def c12(o):
    f = kind(o, "calendar") + ntasks(o, 2)
    if f:
        return f
    for t in o["tasks"]:
        f += date_only(t, "2026-11-27")
    a, b = o["tasks"]
    f += tm(a, fuzzy="MORNING") + tm(b, fuzzy="AFTERNOON")
    return f


case(12, "明天上午交周报，下午去银行开户。", c12)
case(13, "下周三下午三点产品评审，讨论定价、排期和上线。", lambda o: one(
    o, lambda t: dts(t, "2026-12-02T15:00:00")) + F(
    None if sum(w in "".join(o["topics"] + o["facts"] + [o["summary"]]) for w in ("定价", "排期", "上线")) >= 2
    else "topics/facts/summary 没覆盖定价、排期、上线"))
case(14, "Remind me to call Anna tomorrow at 3 pm.", lambda o: one(o, lambda t: dts(t, "2026-11-27T15:00:00")) + F(
    "title 应保留英文" if re.search(r"[\u4e00-\u9fff]", o["title"]) else None))
case(15, "每天早上八点十五和晚上八点四十五吃药。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=DAILY;BYHOUR=8;BYMINUTE=15", "FREQ=DAILY;BYHOUR=20;BYMINUTE=45"),
    lambda t: dts(t, "2026-11-26T20:45:00")))
case(16, "每天早晚八点吃药。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=DAILY;BYHOUR=8;BYMINUTE=0", "FREQ=DAILY;BYHOUR=20;BYMINUTE=0"),
    lambda t: dts(t, "2026-11-26T20:00:00")))
case(17, "每周三和周五下午五点开会。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=WEEKLY;BYDAY=WE,FR;BYHOUR=17;BYMINUTE=0"),
    lambda t: dts(t, "2026-11-27T17:00:00"), lambda t: rf(t, "DUE_DATE")))
case(18, "周三一点半，周五十二点半都要开会。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=WEEKLY;BYDAY=WE;BYHOUR=13;BYMINUTE=30",
                          "FREQ=WEEKLY;BYDAY=FR;BYHOUR=12;BYMINUTE=30"),
    lambda t: dts(t, "2026-11-27T12:30:00"), lambda t: rf(t, "DUE_DATE")))
case(19, "下周三下午三点面试。", lambda o: one(o, lambda t: dts(t, "2026-12-02T15:00:00"), rules_empty,
                                              lambda t: rf(t, None)))
case(20, "明天上午十点打电话。", lambda o: one(
    o, lambda t: dts(t, "2026-11-27T10:00:00"), lambda t: tm(t, allday=False, fuzzy=None, dur=None), rules_empty))
for n, s, p in [(21, "明天早上开会。", "MORNING"), (22, "明天上午开会。", "MORNING"), (23, "明天中午吃饭。", "NOON"),
                (24, "明天下午开会。", "AFTERNOON"), (25, "明天晚上开会。", "EVENING"), (26, "明天睡前吃药。", "NIGHT")]:
    case(n, s, (lambda p: lambda o: one(o, lambda t: date_only(t, "2026-11-27"),
                                        lambda t: tm(t, allday=False, fuzzy=p), rules_empty))(p))
case(27, "周五提交报销。", lambda o: one(o, lambda t: date_only(t, "2026-11-27"),
                                        lambda t: tm(t, allday=True, fuzzy=None)))
case(28, "今天早上七点记得吃药。", lambda o: one(o, lambda t: dts(t, "2026-11-26T07:00:00")))
case(29, "明天下午两点到三点开会。", lambda o: one(o, lambda t: dts(t, "2026-11-27T14:00:00"),
                                                  lambda t: tm(t, dur=60), rules_empty))
case(30, "明天下午两点开会，开一个半小时。", lambda o: one(o, lambda t: dts(t, "2026-11-27T14:00:00"),
                                                         lambda t: tm(t, dur=90)))
case(31, "每周一晚上十一点半到十二点半做服务器备份。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=WEEKLY;BYDAY=MO;BYHOUR=23;BYMINUTE=30"), lambda t: tm(t, dur=60),
    lambda t: dts(t, "2026-11-30T23:30:00")))
case(32, "工作日每天早上九点打卡。", lambda o: one(
    o, lambda t: rules_eq(t, f"FREQ=WEEKLY;BYDAY={WD5};BYHOUR=9;BYMINUTE=0"),
    lambda t: dts_any(t, "2026-11-26T09:00:00", "2026-11-27T09:00:00"), lambda t: rf(t, "DUE_DATE")))
case(33, "每周三下午三点例会。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=WEEKLY;BYDAY=WE;BYHOUR=15;BYMINUTE=0"),
    lambda t: dts(t, "2026-12-02T15:00:00"), lambda t: rf(t, "DUE_DATE")))
case(34, "每月五号还信用卡。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=MONTHLY;BYMONTHDAY=5"), lambda t: tm(t, allday=True),
    lambda t: date_only(t, "2026-12-05"), lambda t: rf(t, "DUE_DATE")))
case(35, "从明天开始，连续三天早上八点提醒我喝水。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=DAILY;COUNT=3;BYHOUR=8;BYMINUTE=0"),
    lambda t: dts(t, "2026-11-27T08:00:00"), lambda t: rf(t, "DUE_DATE")))
case(36, "下周三到周五早上五点起床。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=DAILY;COUNT=3;BYHOUR=5;BYMINUTE=0"), lambda t: dts(t, "2026-12-02T05:00:00")))


def c_comp(o):
    f = F(None if o["tasks"] else "无 task")
    return f + sum((rf(t, "COMPLETION_DATE") for t in o["tasks"]), [])


case(37, "每次浇完花，隔三天再浇。", c_comp)
case(38, "做完这次拉伸之后，每隔两天再提醒我。", c_comp)
case(39, "每次复习完，间隔一天再复习。", c_comp)


def c40(o):
    def t_(t):
        f = []
        got = rule_set(t)
        if len(got) != 1:
            return [f"rrule_set={t['rrule_set']} 期望一条 DAILY+UNTIL"]
        r = next(iter(got))
        if "FREQ=DAILY" not in r or "UNTIL=20261206" not in r or "COUNT" in r:
            f.append(f"规则 {r} 期望 FREQ=DAILY;UNTIL=2026-12-06 且无 COUNT")
        return f + no_byhour(t) + tm(t, fuzzy="MORNING") + date_only(t, "2026-11-27") + rf(t, "DUE_DATE")
    return one(o, t_)


case(40, "从明天起每天早上跑步，跑到下周日。", c40)
case(41, "每天晚上十点读书。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=DAILY;BYHOUR=22;BYMINUTE=0"), lambda t: dts(t, "2026-11-26T22:00:00"),
    lambda t: F("出现 UNTIL" if any("UNTIL" in r for r in t["rrule_set"]) else None)))
case(42, "固定每周二交日报。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=WEEKLY;BYDAY=TU"), lambda t: tm(t, allday=True),
    lambda t: date_only(t, "2026-12-01"), lambda t: rf(t, "DUE_DATE")))
case(43, "每次周四下午复盘。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=WEEKLY;BYDAY=TH"), lambda t: tm(t, fuzzy="AFTERNOON"),
    lambda t: date_only(t, "2026-11-26"), lambda t: rf(t, "DUE_DATE")))
case(44, "周三和周五都要去健身房。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=WEEKLY;BYDAY=WE,FR"), lambda t: tm(t, allday=True),
    lambda t: date_only(t, "2026-11-27"), lambda t: rf(t, "DUE_DATE")))
case(45, "每周除了周六周日，其他时间都要打卡。", lambda o: one(
    o, lambda t: rules_eq(t, f"FREQ=WEEKLY;BYDAY={WD5}"), lambda t: tm(t, allday=True),
    lambda t: date_only(t, "2026-11-26"), lambda t: rf(t, "DUE_DATE")))
case(46, "这周六早上九点打球。", lambda o: one(o, lambda t: dts(t, "2026-11-28T09:00:00"), rules_empty,
                                              lambda t: rf(t, None)))
case(47, "下周六早上九点打球。", lambda o: one(o, lambda t: dts(t, "2026-12-05T09:00:00"), rules_empty,
                                              lambda t: rf(t, None)))
case(48, "每月最后一天发工资。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=MONTHLY;BYMONTHDAY=-1"), lambda t: tm(t, allday=True),
    lambda t: date_only(t, "2026-11-30"), lambda t: rf(t, "DUE_DATE")))
case(49, "每月最后一个工作日提交工时。", lambda o: one(
    o, lambda t: rules_eq(t, f"FREQ=MONTHLY;BYDAY={WD5};BYSETPOS=-1"),
    lambda t: dts_any(t, "2026-11-30"), lambda t: rf(t, "DUE_DATE")))
case(50, "每年十二月第三个星期三团建。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=YEARLY;BYMONTH=12;BYDAY=3WE"), lambda t: dts(t, "2026-12-16"),
    lambda t: rf(t, "DUE_DATE")))
case(51, "每季度第一天做预算。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=MONTHLY;INTERVAL=3;BYMONTHDAY=1"),
    lambda t: dts_any(t, "2026-12-01", "2027-01-01"), lambda t: rf(t, "DUE_DATE")))
case(52, "每小时量一次血压。", lambda o: sum((F("出现 HOURLY" if any("HOURLY" in r.upper() for r in t["rrule_set"]) else None)
                                         for t in o["tasks"]), []))
case(53, "每周一开会，法定节假日跳过。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=WEEKLY;BYDAY=MO"), lambda t: hp(t, "SKIP"),
    lambda t: dts(t, "2026-11-30")))
case(54, "每月五号还款，碰到节假日就顺延。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=MONTHLY;BYMONTHDAY=5"), lambda t: hp(t, "POSTPONE"),
    lambda t: dts(t, "2026-12-05")))


def lunar(m, d, leap):
    def c(o):
        def t_(t):
            lr = t["exceptions"]["lunar_rule"]
            f = rules_empty(t)
            if lr is None:
                return f + ["lunar_rule 为 null"]
            if (lr["month"], lr["day"], lr["is_leap_month"]) != (m, d, leap):
                f.append(f"lunar_rule={lr} 期望 month={m} day={d} leap={leap}")
            return f
        return one(o, t_)
    return c


case(55, "农历八月十五提醒我买月饼。", lunar(8, 15, False))
case(56, "闰四月初一祭祖。", lunar(4, 1, True))
case(57, "今天下午四点取快递。", lambda o: one(o, lambda t: dts(t, "2026-11-29T16:00:00"),
                                              lambda t: tm(t, allday=False)), SUN)
case(58, "明天上午九点看牙医。", lambda o: one(o, lambda t: dts(t, "2026-11-30T09:00:00")), SUN)
case(59, "下周一早上九点开会。", lambda o: one(o, lambda t: dts(t, "2026-11-30T09:00:00")), SUN)
case(60, "本周日晚上家庭聚餐。", lambda o: one(o, lambda t: date_only(t, "2026-11-29"),
                                             lambda t: tm(t, fuzzy="EVENING")), SUN)
case(61, "下周日交周报。", lambda o: one(o, lambda t: date_only(t, "2026-12-06")), SUN)
case(62, "下周四下午评审。", lambda o: one(o, lambda t: date_only(t, "2026-12-03"),
                                          lambda t: tm(t, fuzzy="AFTERNOON")), SUN)
case(63, "本周四下午三点有个会。", lambda o: one(o, lambda t: dts(t, "2026-11-26T15:00:00")), SUN)
case(64, "这周四交的报告帮我记一下。", lambda o: one(o, lambda t: date_only(t, "2026-11-26"),
                                                    lambda t: tm(t, allday=True)), SUN)
case(65, "下周一到周五每天早上九点站会。", lambda o: one(
    o, lambda t: rules_eq(t, "FREQ=DAILY;COUNT=5;BYHOUR=9;BYMINUTE=0"), lambda t: dts(t, "2026-11-30T09:00:00")), SUN)
case(66, "本周把合同寄出。", lambda o: one(o, lambda t: date_only(t, "2026-11-29") if len(t["dtstart"] or "") == 10
                                          else dts(t, "2026-11-29")), SUN)
case(67, "下周一下午演示。", lambda o: one(o, lambda t: date_only(t, "2026-11-30"),
                                         lambda t: tm(t, fuzzy="AFTERNOON")), SUN)

# ---------------------------------------------------------- structure (全局)
TOP = {"title", "kind", "someday", "summary", "topics", "facts", "tasks"}
TASK = {"title", "dtstart", "timezone", "rrule_set", "time_meta", "exceptions", "repeat_from",
        "human_readable_summary"}


def structure(n, o):
    f = []
    if set(o) != TOP:
        f.append(f"顶层字段 {sorted(o)}")
    if not o.get("summary"):
        f.append("summary 为空")
    if not 2 <= len(o.get("topics", [])) <= 5:
        f.append(f"topics 数量 {len(o.get('topics', []))}")
    if o["tasks"] == [] and o["kind"] != "note":
        f.append("tasks 为 [] 但 kind 不是 note")
    if o["kind"] == "note" and o["tasks"]:
        f.append("kind=note 但有 tasks")
    for t in o["tasks"]:
        if set(t) != TASK:
            f.append(f"task 字段 {sorted(t)}")
        if t["timezone"] != "Asia/Shanghai":
            f.append(f"timezone={t['timezone']}")
        tmeta = t["time_meta"]
        if (tmeta["is_all_day"] or tmeta["fuzzy_period"]) and t["dtstart"] and len(t["dtstart"]) > 10:
            f.append(f"全天或模糊时段但 dtstart 带钟点: {t['dtstart']}")
        if o["kind"] == "todo" and (t["dtstart"] is not None or t["rrule_set"]):
            f.append("todo 的 dtstart/rrule 应为 null/[]")
        for r in t["rrule_set"]:
            if r.upper().startswith("RRULE") or "DTSTART" in r.upper():
                f.append(f"规则带前缀: {r}")
            fr = re.search(r"FREQ=(\w+)", r)
            if not fr or fr.group(1) not in ("DAILY", "WEEKLY", "MONTHLY", "YEARLY"):
                f.append(f"FREQ 非法: {r}")
            if len(re.findall(r"BYHOUR=", r)) > 1 or len(re.findall(r"BYMINUTE=", r)) > 1:
                f.append(f"多对 BYHOUR/BYMINUTE: {r}")
            if re.search(r"BYHOUR=[^;]*,", r):
                f.append(f"BYHOUR 列表: {r}")
            if "COUNT=" in r and "UNTIL=" in r:
                f.append(f"COUNT 与 UNTIL 同在: {r}")
        if t["exceptions"]["lunar_rule"] is not None and n not in (55, 56):
            f.append("非农历用例出现 lunar_rule")
    return f


def run_one(n, round_i):
    text, created, check = CASES[n]
    o, err = call(text, created)
    if o is None:
        return n, round_i, None, [f"请求失败 {err}"]
    try:
        fails = structure(n, o) + check(o)
    except Exception as e:  # noqa: BLE001
        fails = [f"检查异常 {e!r}"]
    return n, round_i, o, fails


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=1)
    ap.add_argument("--only", default="")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--out", default="")
    a = ap.parse_args()
    ids = [int(x) for x in a.only.split(",") if x] or sorted(CASES)
    jobs = [(n, r) for n in ids for r in range(a.rounds)]
    results = {}
    with ThreadPoolExecutor(a.workers) as ex:
        for fut in as_completed([ex.submit(run_one, n, r) for n, r in jobs]):
            n, r, o, fails = fut.result()
            results.setdefault(n, []).append((o, fails))
            print(f"{'PASS' if not fails else 'FAIL'} #{n} r{r}", flush=True)
    bad = 0
    print("\n================ 汇总 ================")
    for n in ids:
        rs = results[n]
        ok = sum(1 for _, f in rs if not f)
        bad += len(rs) - ok
        print(f"#{n:>2} {CASES[n][0]}  [{ok}/{len(rs)}]")
        for o, f in rs:
            for x in f:
                print(f"     - {x}")
    print(f"\n未通过 {bad} / {len(jobs)}")
    if a.out:
        json.dump({str(n): [{"output": o, "fails": f} for o, f in results[n]] for n in ids},
                  open(a.out, "w"), ensure_ascii=False, indent=1)
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()

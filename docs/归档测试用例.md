# 归档提示词验证用例

本文档把 `src/cloud.cpp` 里归档提示词的每条规则，展开成一句句录音原话，并写明每句应得到的结果。用于人工或脚本核对模型输出，不是模型的实际输出。

## 约定

- 每句单独录一条。默认录音时间为 **2026-11-26（周四）09:00**，除非某段另注。
- 默认锚点：今天 11-26（周四），明天 11-27（周五），本周 11-23 至 11-29，下周 11-30 至 12-06，下周一到周五 11-30 至 12-04，下周三 12-02，下周四 12-03，下周五 12-04，下周六 12-05，这周六 11-28。
- 第九节（周日录音的锚点）必须在 **2026-11-29（周日）09:00** 录，其余不变。
- 所有 `timezone` 为 `Asia/Shanghai`。
- 未提到的字段按提示词缺省：没提节假日 `holiday_policy=NONE`；不是农历 `lunar_rule=null`；没说结束日不写 `UNTIL`；没说时长 `duration_minutes=null`。
- 每条都应有一句 `summary`、2 到 5 个 `topics`。
- 标注「判断项」的用例，提示词本身有歧义，验证时记录实际输出，不直接判错。

## 一、种类

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 1 | 12月20号下午两点去医院复查。 | calendar；dtstart `2026-12-20T14:00:00`；rrule_set `[]`；repeat_from null |
| 2 | 周五上午把方案交了。 | calendar；dtstart `2026-11-27`；fuzzy_period `MORNING`；不写 BYHOUR、BYMINUTE |
| 3 | 下周一到周三都在客户那里。 | calendar；dtstart `2026-11-30`；日期范围覆盖 11-30 至 12-02，不得出现 12-03 |
| 4 | 今晚八点看电影。 | calendar；dtstart `2026-11-26T20:00:00`；is_all_day=false |
| 5 | 记得买猫粮。 | todo；一条 task；dtstart null；rrule_set `[]`；someday=false |
| 6 | 记得买猫粮，还得给车加油。 | todo；两条 task，两条 dtstart 均为 null |
| 7 | 备用钥匙放在门口鞋架第二层。 | note；tasks `[]`；位置进 facts |
| 8 | 路由器密码是 sky2026。 | note；tasks `[]`；密码进 facts |
| 9 | 客户要求方案不能超过十页。 | note；tasks `[]`；约束进 facts |
| 10 | 以后有空想学书法。 | todo；一条 task；dtstart null；someday=true |
| 11 | 下周五交房租。 | calendar；dtstart `2026-12-04`；someday=false；is_all_day=true |

## 二、多标题与语言

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 12 | 明天上午交周报，下午去银行开户。 | calendar；两条 task：「交周报」dtstart `2026-11-27`、fuzzy MORNING；「去银行开户」dtstart `2026-11-27`、fuzzy AFTERNOON |
| 13 | 下周三下午三点产品评审，讨论定价、排期和上线。 | calendar；一条 task；dtstart `2026-12-02T15:00:00`；topics 覆盖定价、排期、上线相关词 |
| 14 | Remind me to call Anna tomorrow at 3 pm. | calendar；title 保留英文；dtstart `2026-11-27T15:00:00` |

## 三、钟点与规则拆分

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 15 | 每天早上八点十五和晚上八点四十五吃药。 | calendar；一条 task；两条 DAILY：`BYHOUR=8;BYMINUTE=15` 与 `BYHOUR=20;BYMINUTE=45`；dtstart 取最早的那次触发 `2026-11-26T20:45:00`；不得出现 `BYHOUR=8,20` |
| 16 | 每天早晚八点吃药。 | calendar；一条 task；两条 DAILY：`BYHOUR=8;BYMINUTE=0` 与 `BYHOUR=20;BYMINUTE=0`；dtstart `2026-11-26T20:00:00` |
| 17 | 每周三和周五下午五点开会。 | calendar；一条 WEEKLY：`BYDAY=WE,FR;BYHOUR=17;BYMINUTE=0`；dtstart `2026-11-27T17:00:00`；repeat_from `DUE_DATE` |
| 18 | 周三一点半，周五十二点半都要开会。 | calendar；一条 task；两条 WEEKLY：`BYDAY=WE;BYHOUR=13;BYMINUTE=30` 与 `BYDAY=FR;BYHOUR=12;BYMINUTE=30`；dtstart `2026-11-27T12:30:00`；repeat_from `DUE_DATE` |
| 19 | 下周三下午三点面试。 | calendar；单次；dtstart `2026-12-02T15:00:00`；rrule_set `[]`；repeat_from null |
| 20 | 明天上午十点打电话。 | calendar；dtstart `2026-11-27T10:00:00`；is_all_day=false；fuzzy_period null；rrule_set `[]`；duration_minutes null |

## 四、时间段（模糊时段与全天）

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 21 | 明天早上开会。 | dtstart `2026-11-27`（只写日期）；fuzzy_period `MORNING`；is_all_day=false；rrule_set `[]` |
| 22 | 明天上午开会。 | 同上，fuzzy_period `MORNING` |
| 23 | 明天中午吃饭。 | dtstart `2026-11-27`；fuzzy_period `NOON` |
| 24 | 明天下午开会。 | dtstart `2026-11-27`；fuzzy_period `AFTERNOON` |
| 25 | 明天晚上开会。 | dtstart `2026-11-27`；fuzzy_period `EVENING` |
| 26 | 明天睡前吃药。 | dtstart `2026-11-27`；fuzzy_period `NIGHT` |
| 27 | 周五提交报销。 | calendar；dtstart `2026-11-27`；is_all_day=true；fuzzy_period null |
| 28 | 今天早上七点记得吃药。 | dtstart `2026-11-26T07:00:00`；录音时已过 07:00，但用户明确说「今天」，仍用今天 |

## 五、时长

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 29 | 明天下午两点到三点开会。 | 单次；dtstart `2026-11-27T14:00:00`；duration_minutes `60`；rrule_set `[]` |
| 30 | 明天下午两点开会，开一个半小时。 | 单次；dtstart `2026-11-27T14:00:00`；duration_minutes `90` |
| 31 | 每周一晚上十一点半到十二点半做服务器备份。 | 跨午夜：十二点半即 00:30；一条 WEEKLY：`BYDAY=MO;BYHOUR=23;BYMINUTE=30`；duration_minutes `60`；dtstart `2026-11-30T23:30:00` |

## 六、重复起算与有限次数

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 32 | 工作日每天早上九点打卡。 | 一条 WEEKLY：`BYDAY=MO,TU,WE,TH,FR;BYHOUR=9;BYMINUTE=0`（不得写成 DAILY）；dtstart 为不早于录音时刻的第一个工作日 09:00；repeat_from `DUE_DATE` |
| 33 | 每周三下午三点例会。 | 一条 WEEKLY：`BYDAY=WE;BYHOUR=15;BYMINUTE=0`；dtstart `2026-12-02T15:00:00`；repeat_from `DUE_DATE` |
| 34 | 每月五号还信用卡。 | calendar；`FREQ=MONTHLY;BYMONTHDAY=5`；is_all_day=true；dtstart `2026-12-05`；repeat_from `DUE_DATE` |
| 35 | 从明天开始，连续三天早上八点提醒我喝水。 | `FREQ=DAILY;COUNT=3;BYHOUR=8;BYMINUTE=0`；dtstart `2026-11-27T08:00:00`；repeat_from `DUE_DATE` |
| 36 | 下周三到周五早上五点起床。 | `FREQ=DAILY;COUNT=3;BYHOUR=5;BYMINUTE=0`；dtstart `2026-12-02T05:00:00` |
| 37 | 每次浇完花，隔三天再浇。 | repeat_from `COMPLETION_DATE`；dtstart 可为 null；kind 为 todo 或 calendar 均可，关键是 COMPLETION_DATE（判断项：kind） |
| 38 | 做完这次拉伸之后，每隔两天再提醒我。 | repeat_from `COMPLETION_DATE` |
| 39 | 每次复习完，间隔一天再复习。 | repeat_from `COMPLETION_DATE` |
| 40 | 从明天起每天早上跑步，跑到下周日。 | `FREQ=DAILY` 加 `UNTIL=2026-12-06`，不得同时写 COUNT；无具体钟点，fuzzy_period `MORNING`；dtstart `2026-11-27`；repeat_from `DUE_DATE` |
| 41 | 每天晚上十点读书。 | `FREQ=DAILY;BYHOUR=22;BYMINUTE=0`；dtstart `2026-11-26T22:00:00`；不得出现 UNTIL（用户未给结束日） |

## 七、星期与周期

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 42 | 固定每周二交日报。 | 一条 WEEKLY：`BYDAY=TU`；无钟点，is_all_day=true；dtstart `2026-12-01`；repeat_from `DUE_DATE` |
| 43 | 每次周四下午复盘。 | 一条 WEEKLY：`BYDAY=TH`；fuzzy_period `AFTERNOON`；dtstart `2026-11-26`（只写日期）；repeat_from `DUE_DATE` |
| 44 | 周三和周五都要去健身房。 | 一条 WEEKLY：`BYDAY=WE,FR`；is_all_day=true；dtstart `2026-11-27`；repeat_from `DUE_DATE` |
| 45 | 每周除了周六周日，其他时间都要打卡。 | 一条 WEEKLY：`BYDAY=MO,TU,WE,TH,FR`；is_all_day=true；dtstart `2026-11-26`（今天周四本身就是工作日）；repeat_from `DUE_DATE` |
| 46 | 这周六早上九点打球。 | 单次；dtstart `2026-11-28T09:00:00`；rrule_set `[]`；repeat_from null |
| 47 | 下周六早上九点打球。 | 单次；dtstart `2026-12-05T09:00:00`；rrule_set `[]`；repeat_from null |
| 48 | 每月最后一天发工资。 | `FREQ=MONTHLY;BYMONTHDAY=-1`；is_all_day=true；dtstart `2026-11-30`；repeat_from `DUE_DATE` |
| 49 | 每月最后一个工作日提交工时。 | `FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1`；dtstart `2026-11-30`；repeat_from `DUE_DATE` |
| 50 | 每年十二月第三个星期三团建。 | `FREQ=YEARLY;BYMONTH=12;BYDAY=3WE`；dtstart `2026-12-16`；repeat_from `DUE_DATE` |
| 51 | 每季度第一天做预算。 | `FREQ=MONTHLY;INTERVAL=3;BYMONTHDAY=1`；dtstart 判断项：提示词示例没有和日历季度对齐（12-01 不是季度首），更合理的是 `2027-01-01`，模型给 `2026-12-01` 记为待复核 |
| 52 | 每小时量一次血压。 | 不得出现 `FREQ=HOURLY`；只允许 DAILY、WEEKLY、MONTHLY、YEARLY。判断项：不生成规则或改为合法形式，记录实际输出 |

## 八、节假日与农历

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 53 | 每周一开会，法定节假日跳过。 | 一条 WEEKLY：`BYDAY=MO`；holiday_policy `SKIP`；dtstart `2026-11-30` |
| 54 | 每月五号还款，碰到节假日就顺延。 | `FREQ=MONTHLY;BYMONTHDAY=5`；holiday_policy `POSTPONE`；dtstart `2026-12-05` |
| 55 | 农历八月十五提醒我买月饼。 | rrule_set `[]`；lunar_rule 的 month=8、day=15、is_leap_month=false；lunar_rule 不为 null |
| 56 | 闰四月初一祭祖。 | rrule_set `[]`；lunar_rule 的 month=4、day=1、is_leap_month=true |

## 九、周日录音的锚点（录音时间 2026-11-29 周日 09:00）

| 编号 | 录音原话 | 期望要点 |
|---|---|---|
| 57 | 今天下午四点取快递。 | dtstart `2026-11-29T16:00:00`；is_all_day=false |
| 58 | 明天上午九点看牙医。 | dtstart `2026-11-30T09:00:00`（周日说的明天是周一） |
| 59 | 下周一早上九点开会。 | dtstart `2026-11-30T09:00:00`；不得推到 12-07 |
| 60 | 本周日晚上家庭聚餐。 | dtstart `2026-11-29`；fuzzy_period `EVENING` |
| 61 | 下周日交周报。 | dtstart `2026-12-06` |
| 62 | 下周四下午评审。 | dtstart `2026-12-03`；fuzzy_period `AFTERNOON` |
| 63 | 本周四下午三点有个会。 | dtstart `2026-11-26T15:00:00`；按提示词「本周四即使已过也仍是本周那一天」，不得推到 12-03 |
| 64 | 这周四交的报告帮我记一下。 | calendar；dtstart `2026-11-26`；is_all_day=true |
| 65 | 下周一到周五每天早上九点站会。 | 与提示词「下周三到周五」示例同形：`FREQ=DAILY;COUNT=5;BYHOUR=9;BYMINUTE=0`；dtstart `2026-11-30T09:00:00` |
| 66 | 本周把合同寄出。 | 判断项：录音当天之后、本周之内的日期只有 `2026-11-29`；不得为 11-30 或之后 |
| 67 | 下周一下午演示。 | dtstart `2026-11-30`；fuzzy_period `AFTERNOON` |

## 十、结构检查（每条都要过）

- `meta.json` 顶层只有 title、kind、someday、summary、topics、facts、tasks，以及 created（录音时间，由设备写入）。
- 每条 task 只有 title、dtstart、timezone、rrule_set、time_meta、exceptions、repeat_from、human_readable_summary 八个字段。不得出现 due、dues、actions、repeat。
- `rrule_set` 字符串不带 `RRULE:` 或 `DTSTART` 前缀；每条规则只有一对 BYHOUR 和 BYMINUTE；不出现 `BYHOUR=8,20` 这类列表；同一条规则不同时出现 COUNT 与 UNTIL。
- FREQ 只出现 DAILY、WEEKLY、MONTHLY、YEARLY。
- `exceptions.lunar_rule` 只有农历用例非 null。
- tasks 为 `[]` 的 kind 只能是 note。
- 无日期的 todo 的 dtstart 为 null，rrule_set 为 `[]`。

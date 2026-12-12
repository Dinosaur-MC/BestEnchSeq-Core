# 求解目标与 options 设计

> 状态：2026-12 评审修订（PR #1 后续）。本文是 `SearchConfig` 两个偏好维度与 `options` 的唯一语义说明；代码在 `src/domain/algorithm/types/ConfigTypes.h`。

## 1. 两个独立维度，四种组合

求解器有 **两个互相独立的布尔维度**，不是互斥枚举。两维各开/关，共四种组合：

| `minPenaltyFirst` | `capFirst` | 结果顺序（字典序） |
| --- | --- | --- |
| `true`（默认） | `true`（默认） | ① 每步 ≤ `max_step_cost` 的方案优先 ② 最终 `prior_penalty` n 小 ③ 总花费小 |
| `true` | `false` | ① 最终 `prior_penalty` n 小 ② 总花费小；cap 完全忽略 |
| `false` | `true` | ① 每步 ≤ `max_step_cost` 的方案优先 ② 总花费小；ppn 不参与比较 |
| `false` | `false` | 只比总花费；cap 与 ppn 都不参与 |

`penalty` 的度量是**最终物品的 `prior_penalty` n**（下一轮 RepairCost 的指数），不是步骤惩罚之和，也不是操作次数。计算上等于合并树的根 `ppn`。

两维都开启时，**cap 是可行域过滤，penalty 是目标**：先取 cap 可行集合，再在其中最小化 ppn，最后最小化花费。`capFirst` 是软过滤——没有任何 ≤cap 方案时不报错，退回其余维度。`max_step_cost=0` 关闭 cap 维度。

## 2. 默认值与算法

- 默认算法：`bb_dp`（direct / inventory 全部模式）；`dp_merge`、`hamming` 仍可显式选择。
- 默认偏好：`minPenaltyFirst=true`、`capFirst=true`（即四组合中的第一行）。
- 默认 `max_step_cost`：`39`（vanilla “Too Expensive” 阈值）。`0` 表示关闭 cap。
- 偏好通过 `SearchConfig::min_penalty_first` / `SearchConfig::cap_first` 传递；所有内建策略都能读到，插件策略也随 `AlgorithmInput` 收到。
- 精确策略（`bb_dp` / `dp_merge`，含权重类快速通道）对四种组合都给出最优解；`hamming` 是构造式启发，只保证可行，不保证任一目标最优；插件是否优化由插件实现决定。

## 3. 输入面

### 3.1 库存 JSON（CLI `--input` / C ABI / Web 共用）

```json
{
  "target": { "equipment": "diamond_sword",
              "enchantments": [{"id":"sharpness","level":5}] },
  "items": [ ... ],
  "algorithm": "bb_dp",
  "options": {
    "minPenaltyFirst": true,
    "capFirst": true,
    "max_step_cost": 39
  }
}
```

- 两个布尔字段都可省略；省略 = `true`（保留 `SearchConfig` 默认）。
- `max_step_cost`：非负整数；`0` = 关闭 cap；内部 `-1` = 未指定（对外不推荐写 `-1`）。
- 负值（`< -1` 或显式 `-1` 以外的负数）由 CLI/Web/C ABI 校验拒绝，不静默回退。
- `options` 只在顶层；不进入 `items`。

### 3.2 CLI direct / 通用参数

direct 模式没有 JSON `options` 时，用既有 `--algo-opt` 传递两个布尔键：

```bash
besq --target 'diamond_sword[sharpness=5]' --source 'sharpness=2' \
     --algo-opt minPenaltyFirst=true,capFirst=false

besq --input task.json --algo-opt capFirst=true,max_step_cost=39
```

`--algo-opt` 接受 `minPenaltyFirst|penalty` 与 `capFirst|cap`，值支持 `true/false/1/0/on/off/yes/no`；两个键和 `max_step_cost` 会提升到 `SearchConfig` 类型字段，其余 `k=v` 仍进 `extra`。优先级：默认值 < JSON `options` < `--algo-opt`。

### 3.3 C ABI / Web

- `besq_solve(ctx, json)` 与 `POST /api/solve` 接受与 3.1 相同的 `options` 对象。
- 两者都先解析 `options`，再沿用各自已有的 `max_solutions` / `max_search_time_ms` 等字段。
- Web 的 `WebTaskDto.options` 可选；缺省时两个维度都按默认 `true`。

## 4. 算法行为

### 4.1 `bb_dp`

- 比较键统一为：`(cap_ok, ppn, cost)`，其中 `cap_ok` 仅在 `capFirst && max_step_cost>0` 时参与；`ppn` 仅在 `minPenaltyFirst` 时参与。
- `capFirst && cap>0` 先跑 Pass A（≤cap），无解再跑 Pass B（放开）；`capFirst=false` 直接 Pass B。
- `minPenaltyFirst=true` 时不得用 cost 上界剪枝：低 ppn 方案可能更贵；`bound=INT32_MAX`，并跳过 `_best_cost` 动态 cost prune（否则 23/ppn3 会把 25/ppn2 剪掉）。这是本次评审发现并修复的 bug。
- `minPenaltyFirst=false` 时保持 cost 上界剪枝；`capFirst=true` 的 Pass A 内部同样按 cost 剪枝。

### 4.2 `dp_merge`

- 通用搜索的 Pareto 维度为 `(ppn, max_step, cost)`，四种组合都能从同一前沿中选出。
- 选择顺序与 4.1 相同：`cap_ok`（若 `capFirst`）→ `ppn`（若 `minPenaltyFirst`）→ `cost`。
- 权重类快速通道：`capFirst && cap>0` 先尝试 cap 前沿；无解再放开。若 `minPenaltyFirst`，每个前沿取最低 height（ppn）；否则取最低 cost。
- checkpoint 序列化包含两个偏好标志与 `max_step`；文件版本升到 v5。

### 4.3 `hamming` / 插件

- `hamming` 是构造式启发，不承诺四种组合中任一目标最优；`SearchConfig` 字段仍可读，后续可加 cap/ppn 感知构造。
- 插件通过 `AlgorithmInput.config.search.min_penalty_first` / `cap_first` 读取两个维度；没有实现这些选择的插件退化为其原有行为，不会被框架伪造结果。

## 5. 校验与错误

- 非布尔值（`--algo-opt minPenaltyFirst=fastest`、JSON 字符串等）：`invalid_value` / schema 类型错误，不静默回退。
- `max_step_cost < 0`（除 DTO 的 -1 未指定哨兵）：非法输入。
- `capFirst` 没有任何 ≤cap 方案：**不是错误**；退回其余维度，`bb_dp` 置 `pass_b` 诊断。

## 6. 输出与诊断

- `Solution::total_cost` 仍是总花费；偏好不改变该字段含义。
- `bb_dp` 的 `pass_b` 表示“cap 方案不存在，结果来自放开搜索”。
- 默认两维开启时结果可能仍 `max_step > 39`（当无 ≤cap 方案）；这是软约束回退，不是 bug，不应报不可达。
- 输出 JSON 的 `algorithm` 字段应反映实际策略（默认 `bb_dp`）。

## 7. 检查点

- `Checkpoint::FILE_VERSION = 5`；`SearchConfig` 在 `beam_width` 后写一个 `uint8_t` 标志字节：bit0=`min_penalty_first`，bit1=`cap_first`。
- v4 及更早的 checkpoint 不含这两个独立标志，读取时按旧格式处理/拒绝；不要拿旧 checkpoint 与新偏好混跑。

## 8. 测试

- `test_weight_class_dp`：默认两维开启时 sword_24 = 259、max_step ≤39；显式 `capFirst=false` 时 = 245、max_step 67；`capFirst=true,minPenaltyFirst=false` 时 = 259；两维全关时 = 245。
- `test_inventory_exact`：成本对照 corpus 显式 pin `minPenaltyFirst=false`，避免 penalty 维度用成本换 ppn。
- `test_compact_serializer`：两个偏好标志 roundtrip。
- `test_cli_acceptance`：JSON `options` 两个布尔字段 + `--algo-opt` 覆盖优先级。
- 全量 ctest 见评审报告。

## 9. 非目标 / 后续

- 不做多解 Pareto 输出；每次仍返回一个最优解。
- 不把 cap 变成硬约束；需要硬失败时应由调用方检查 `max_step`。
- 可后续补 first-class CLI `--min-penalty-first` / `--cap-first` / `--max-step-cost`（当前用 `--algo-opt`，JSON 是规范入口）。

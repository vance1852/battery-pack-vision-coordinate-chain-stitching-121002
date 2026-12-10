# 托盘重叠区复核处置报告

- 生成时间(UTC): 2026-12-10T21:27:50Z
- 工作区: `/workspace`
- 决策时钟 T=7.100 s；公差 0.250 mm（衔接）/ 0.200 mm（接入跳变）

## 下批处置

**FULL_RESHOOT_RECOMMENDED**（绑定运行 bench_beta）

- 立即放行旧标定段: TP01, TP02, TP03, TP04, TP05, TP06；独立认证曲段: far
- 扣留待新图复核: TP07–TP12 与曲段 near, mid
- 公开拼接 RMS 两次运行均为 0.142 mm，不能证明交界落点；绑定运行新侧最大偏差 6.440 mm。

## 方案比较

| 方案 | 占用(s) | 窗口完成(s) | 可沿用教点 | 连续性/证据 | 结论 |
|---|---|---|---|---|---|
| 局部改轨 | 6.400 | 10.800 (窗末 15.000) | 6 个旧点 | 路线候选包络/曲段极值/双台架格/ tray34 冲突 | 不可整段办理 |
| 全台重拍四幅 | 11.900 | 16.300 (窗末 21.000) | 6 个旧点保留 | 覆盖全部帧与格；新图后可复跑复核 | 推荐恢复方案 |

## 冲突与最早恢复

- `CONFLICT_TRAY34_ACCEPTED_ACCESS` @ tray34 / TP05 / D01 near->mid: Local reroute changes adjacent access of the in-transit tray34 (accepted through TP05, can_reroute=0, needs 6 old teach points). D01 endpoint jump 9.899 mm exceeds residual turn allowance 0.100; turn route robust envelope also fails at the binding run.（锚点 11.500 s）
- `GRID_RANGE_EXCEEDS_HANDOFF_BUDGET` @ grid_schedule:far: Updated two-bench cross-frame residual range exceeds the scheduled entry handoff budget; a single new cell cannot restore clearance for this coverage.（锚点 0.000 s）
- `GRID_RANGE_EXCEEDS_HANDOFF_BUDGET` @ grid_schedule:mid: Updated two-bench cross-frame residual range exceeds the scheduled entry handoff budget; a single new cell cannot restore clearance for this coverage.（锚点 0.000 s）
- `CURVE_PROOF_SCOPE_GAP` @ strip:near: Full cubic Bezier (including analytic mid-curve extremum and adjacent coverage handoff) is not certified by time-valid calibrated cells and candidate markers; already-traversed prefix length cannot be re-adjusted by late markers.（锚点 0.000 s）
- `CURVE_PROOF_SCOPE_GAP` @ strip:mid: Full cubic Bezier (including analytic mid-curve extremum and adjacent coverage handoff) is not certified by time-valid calibrated cells and candidate markers; already-traversed prefix length cannot be re-adjusted by late markers.（锚点 0.000 s）
- `SCHEDULE_WINDOW_MISS` @ tray35 next-batch window: Sequencing the full reshoot after tray34's limit finishes at 23.400 s, past tray35 limit 21.200 s and the full slot end 21.000 s.（锚点 23.400 s）

保守时序（先保 tray34 至 11.500 s，再全拍 11.900 s）下批处置最早 23.400 s，超出 tray35 限 21.200 s，需另开窗口。

## 产物

- `review_report.json` 完整判定依据
- `evidence_manifest.json` 输入哈希
- `replay/` 四台架回放的原始 stdout/stderr/manifest

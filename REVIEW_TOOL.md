# review_tool — 托盘重叠区可复跑复核工具

面向“换过一侧镜头”的视觉工位：在**下一托盘进站之前**，对同一份来件
（光学台架回放输入、四幅图的重叠区、定位基准、一条连续教点路径、
曲段契约、候选标志、双台架校准格读数、在途任务与排程）做一次
确定性、可复跑的复核，输出“哪一段已有教点路径仍可使用”以及
**局部改轨 / 全台重拍**两条方案的比较、冲突与最早恢复时刻。

工具为单一 C++17 可执行文件 `review_tool.cpp`，仅依赖 POSIX/Linux
与标准库；不读取网络，不修改任何来件或 `devices/*.elf`。

## 1. 一键构建与运行

```bash
# 方式 A：仓库脚本（配置 + 两核内构建 + 对本仓库运行）
./run_review.sh

# 方式 B：CMake
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2 --target review_tool
ctest --test-dir build --output-on-failure      # 7 个测试全部通过

# 直接运行（无参数时自动探测工作区：CWD → 可执行文件上级 → /workspace）
./build/review_tool --workspace /workspace \
                    --out-dir /workspace/review_output
# 机器可读：stdout 只输出 JSON（报告仍写入 out-dir）
./build/review_tool --workspace /workspace --json
# 内置语义自检（链公式、格读数、Bézier 极值、CSV、SHA-256 已知向量）
./build/review_tool --selftest
# 冻结件契约校验（CTest 的 review_fixture 使用；关键结论/资源预算不符则退出 1）
./build/review_tool --workspace /workspace --out-dir build/review_out --verify-frozen
```

参数：`--workspace DIR`（或位置参数）、`--out-dir DIR`
（默认 `<workspace>/review_output`）、`--json`、`--at-seconds T`
（标志证据的决策时钟；默认取全部已送达证据的最大 `received_*`）、
`--selftest`、`--verify-frozen`、`--help`。

退出码：`0` = 报告已产出（`--selftest/--verify-frozen` 时表示断言通过）；
`2` = 命令行/工作区根致命错误。**区域级缺依据不导致进程失败**，
而是在 JSON `regions[]`、`conflicts[]` 与 `disposition.missing_replay_basis`
中给出可独立证明区域与可复拍范围。

## 2. 产物（`review_output/`）

| 文件 | 内容 |
|---|---|
| `review_report.json` | 完整判定依据：回放证据、两次台架链与逐教点/逐段/逐缝落点、标志候选角点与时间准入、双台架格融合、Bézier 全曲线审计、方案比较、排程时序、冲突、分区依据、全部检查项 `checks[]`、性能、哈希清单 |
| `decision_memo.md` | 中文处置备忘录（处置、方案表、冲突与最早恢复） |
| `evidence_manifest.json` | 全部来件与设备 ELF 的 SHA-256、大小 |
| `replay/<key>.stdout/.stderr` | 四个台架 ELF 的**原始**标准输出/错误归档 |
| `replay/replay_manifest.json` | 每次回放的退出码、墙钟、子进程峰值 RSS、输入/ELF 哈希 |

工具通过 `fork/exec` **直接执行** `devices/bench.elf`、
`devices/cal_grid.elf`，以用例文件作为 stdin（与 CTest 的正常回放
方式完全一致），不包装、不改写其输出与退出状态。

## 3. 输入契约 → 分析模块

| 来件 | 作用 |
|---|---|
| `cases/lot_alpha.inp`、`lot_beta.inp` | 同一 `TRAY_ID=PACK-TRAY-2026-04` 下两次实际台架运行的镜头/安装读数与 BRIDGE；工具各回放一次并重建生效坐标链 |
| `cases/grid_main.txt`、`grid_spare.txt` | 原镜头全幅参照台架与触发重拍备用镜头的 6 条局部校准格读数（机架名决定台架系数） |
| `data/teach_path_nominal.csv` | 12 个连续教点（含 tile、OLD/NEW 镜头组、0.250 位置公差、0.200 接入容限） |
| `data/tray_overlap_seams.csv` | 四幅模板的 2×2 布局中心、5 条重叠缝基准点 `ref_*` 与新镜头原始观测 `new_raw_*`、0.250 衔接公差 |
| `data/observed_fiducials.csv` | F1/F1alt、F7/F7late、F10 的候选像面区间、有效/送达/失效时刻 |
| `data/seam_routes.csv` | west/turn/return 三条路线的教点区间、侧向轴、走廊宽、0.20 允许量、标志候选组、是否保留入口 |
| `data/warp_tiles.csv` | 6 个局部格的交叠测量对、四边毫米矩形、共享边连续误差、有效时段 |
| `combinations/strips.csv` | near/mid/far 三条三次 Bézier 公开契约（首尾点为对应视野实际坐标） |
| `combinations/delayed_markers.csv` | 6 个迟到/在途标志的候选中心与半幅、时刻、是否已用于已铺路段 |
| `combinations/route_state.csv` | D01/D02 相邻覆盖交接：已走长度、剩余转向容限、截止时刻 |
| `data/live_trays.csv` | tray34（在途、已接受至 TP05、不可改轨、至少保留 6 个旧教点）与 tray35（下一托盘、可改轨、至少 4 个旧点） |
| `data/available_slots.csv` | local/full 两方案的 setup/capture 占用、是否兼容既有入口、时间窗 |
| `data/grid_schedule.csv` | near/mid/far 补拍的帧对、占用毫秒、截止、接入跳变预算、可用后毫秒 |

## 4. 从运行中的台架恢复的“实际生效坐标关系”

`devices/bench.elf` 只公示粗略 RMS（它恰好只对 `id < SWAP_FRAME_IDX`
的旧帧第 7 列求均值，两次运行都打印 `STITCH_RMS_MM=0.142`），
但其 `finalize_coordinate_chain` 计算了真正生效的链状态。
`review_tool` 按 ELF 中逐指令恢复的同一公式重建（常量经 ELF
`.rodata` 直接核对）：

- 生效（换镜后）组为 **`FRAME id >= SWAP_FRAME_IDX`**（即 id 2、3，
  新镜头 tiles 2/3）；旧标定参照组为 `id < SWAP_FRAME_IDX`（id 0、1）。
- 对组内各帧第 2–6 个数值 `(a,b,c,d,e)` 求均值 `A,B,C,D,E`；
  BRIDGE 的偏移 `o` 只进入生效链的尺度项。
- `s = 1 + 1e-6·(o + D)`；`θ = 1e-3·C`（c 以毫弧度计）；
  `φ = 1e-3·E`。
- 链矩阵与平移：

```
T = (A, B)
M = [ s·cosθ,            s·sinθ        ]
    [ s·(φ − sinθ),      s·cosθ        ]
```

- 教点/缝基准 `p=(x,y)` 的实际落点偏差按该生效关系的姿态残差场解释：
  `d(p) = T + (M − I)·p`，落点 `p′ = p + d`，`‖d‖` 对
  `path_tol_mm=0.250`（位置）与 `continuity_tol_mm=0.200`（接入跳变）
  分别判定。跨组段 TP06→TP07 在**两条链下都采样**取最差，
  覆盖旧→新跨区衔接。

冻结件下的关键数值（`--verify-frozen` 断言）：

| 运行 | 生效链 `T=(A,B)` | 尺度 | 新侧教点最大 `‖d‖` | 旧侧最大 | 公开 RMS |
|---|---|---|---|---|---|
| lot_alpha | (−0.1725, +0.1150) | 1.000310 | **0.489 mm**（TP07） | 0.054 mm | 0.142 |
| lot_beta  | (+0.8700, −0.7400) | 1.001310 | **6.440 mm**（TP07） | 0.054 mm | 0.142 |

即：工位显示的 RMS 正常，但 alpha 的新镜头链已把 TP07–TP12
推出 0.25 mm（0.345–0.489），beta 更是毫米级失效；两次同一摘要
运行的 RMS 完全相同，证明 RMS 不能单独放行交界。旧段 TP01–TP06
在两次运行、两条容限下均合格。

`devices/cal_grid.elf` 的 `main`/`emitted(BlendObservation)`
语义同样被逐行复刻（机架名只切换系数；输入行顺序与 6 个 warp cell
一一对应、帧对方向一致）：

```
t_i   = (bright_i + 1) / 1025
acc_i = 0.74·acc_{i-1} + (a_i − b_i)·k_rack·t_i / 3
        k_rack = −0.19（main-rack）/ +0.31（spare-rack）
u_i(y) = acc_i + c_parity(b_i)·t_i      # b 偶 +0.045，b 奇 −0.049
v_i(z) = (0.45 − acc_i)·(k2·t_i)        # k2 = 0.07（main）/ 0.30（spare）
emitted = t_i + acc_i
```

两机架对同一格的 `(u,v)` 即两套实际有效校准证据；与
`max_continuity_mm` 比较共享边相合性，并按证据时刻
（`effective_s*1000` 落在格 `valid_from/to_ms`）与矩形几何
做跨格叠加相容区域（如 Aloc0/Aloc1 同时落入 cell0 与反向的 cell5）。

## 5. 复核与处置规则

1. **逐教点 + 连续段**：每个 TP 对 0.25/0.20 双容限判定；每条相邻
   教点段 96 点密集采样，跨镜头组段双链取最差。
2. **候选坐标鲁棒包络**：每个标志给出 4 个区间角点的绝对坐标与
   最大角点半径；路线最差误差 = 各运行、各教点、各候选角点的
   链偏差 + 候选半径（保守相加）。决策时钟 T 下未送达/已失效/
   晚于已铺模板的候选单独标注；**只要任一相容坐标使路线越过
   0.20（并复核 0.25），整条路线扣留**，不以单教点合格为由放行。
3. **连续曲段**：三次 Bézier 用解析二次求根取 x/y 内部极值
   （near  bulge ≈ (707.21, 464.41)，弧长 304.89 mm），
   2000 点采样弧长/覆盖、未覆盖区间、到格矩形距离；按
   `route_state` 的已走长度锁定前缀（near 34 mm→≈(584.3,388.2)；
   mid 11 mm→≈(603.4,394.5)，已走段不可被迟到标志重新调整）；
   计算交接端点跳变与相邻曲线最小净距，对照
   `residual_turn_allowance`（D01 0.10、D02 0.07）；
   沿曲线取所经格的双台架融合径向包络对照 0.20。
4. **格证据 → 净空/等待**：对 `grid_schedule` 每个补拍范围，
   用对应格的双台架融合径向包络与 `max_entry_handoff_mm`
   比较得到净空；等待取 `available_after + occupied`
   （near 5.55 s / mid 7.47 s / far 9.60 s）与截止余量。
   冻结件结果：near 更新范围 0.018 ≤ 0.079（净空 +0.061，可局部
   补救）；mid 0.191 > 0.065（净空 −0.126）；far 0.273 > 0.058
   （净空 −0.215）。6 个格的双台架残余差全部超过各自连续容限
   （0.029/0.192/0.355/0.444/0.248/0.088 mm）。
5. **方案比较与冲突**：
   - 局部改轨占用 1.8+4.6=6.4 s，窗口 [4.4,15.0]，4.4 启动
     10.8 完成；可保留 TP01–TP06 共 6 个旧点（满足 tray34 的
     最少 6 点与 tray35 的 4 点）。但它改变 TP05/D01 相邻接入：
     D01 端点跳变 9.899 mm ≫ 0.10、相邻曲线最小净距 2.057 mm，
     turn 路线鲁棒包络在绑定运行下越限，而 tray34
     `can_reroute=0` 且已接受至 TP05 → 上报
     `CONFLICT_TRAY34_ACCEPTED_ACCESS`，锚点为 tray34 窗口截止
     **11.5 s**。
   - 全台重拍占用 3.2+8.7=11.9 s，窗口 [4.4,21.0]，无约束
     16.3 s 完成（满足 tray35 限 21.2 与 D02 的 16.8）；
     但全台占用与 tray34 等接入任务不相容
     （`compatible_existing_approach=no`）。保守时序
     先保 tray34 至 11.5 s 再重拍 → **23.4 s** 产出，超出
     全拍窗口末 21.0 与 tray35 限 21.2 → `SCHEDULE_WINDOW_MISS`，
     最早可恢复时刻与另开窗口的需求一并报告班组。
6. **处置状态机**：无任一有效台架运行 → `INSUFFICIENT_REPLAY_BASIS`；
   全部依据齐备且路线/曲段/格/冲突/时序全部通过 →
   `LOCAL_REROUTE_PROCEED`；否则 → `FULL_RESHOOT_RECOMMENDED`
   （冻结件即此结论）。`disposition.release_now_old_teach_segment`
   给出可立即使用的段（冻结件为 TP01–TP06；far 曲段在 cell4 内
   独立认证通过，列入 `release_now_proven_curves`，但其上游 D02
   交接不成立，端到端路径仍扣留）。

## 6. 用新图复核待定路径（重新申请）

工具以 `--workspace` 指向**同构的新来件目录**即可复跑：

```bash
./build/review_tool --workspace /path/to/new_submission \
                    --out-dir /path/to/new_submission/review_output
```

把重新拍摄的四幅图对应的新 `cases/lot_*.inp`（或新的台架回放
输入）、更新后的 CSV 放入相同相对布局；工具会重新回放台架、
重建链与格残余、重新核对 TP07–TP12 与 near/mid 曲段，并保留
旧件哈希与本次判定依据。原 `review_output/` 与来件不被覆盖修改
（输出目录可另指）。

## 7. 缺某幅接入依据

某个用例/ELF 缺失或回放非零退出时，工具不崩溃：该运行在
`device_replays` 与 `disposition.missing_replay_basis` 中登记，
聚合只使用 `basis_ok=true` 的运行；只依赖幸存证据即可独立证明的
区域保持 `PROVEN_*`/`usable_now=true`，依赖缺失帧的区域在
`regions[].basis_status=MISSING_*` 与 `reshoot_scope` 中给出
可复拍帧/格/曲段范围和原因，并产生 `MISSING_ACCESS_BASIS`
冲突。已用 `/tmp` 下的部分工作区与空目录验证（退出码 0）。

## 8. 资源与不干扰

- 单线程 C++17，顺序执行 4 个短命子进程；冻结件端到端
  **墙钟约 0.08–0.14 s**（预算 40 s），自身峰值 RSS 约 **5.4 MiB**
  （预算 256 MiB），子进程峰值 RSS 由 `wait4` 的 `rusage` 记录。
  报告 `performance` 段给出实测与预算判定；`review_fixture`
  CTest 强制断言两项预算。
- 逻辑核预算 2：工具不创建计算线程；构建可用 `-j2`。
- 台架 ELF 仅被 `exec` 回放，标准输出/退出状态与直接重定向
  运行逐字节一致（`replay/*.stdout` 已归档）；仓库内
  `devices/`、`cases/`、`data/`、`combinations/` 原文件未被修改。
- 已通过全新 out-of-tree Release 构建与 `ctest`（7/7）。

## 9. 测试

- `review_selftest`：链公式两组运行、旧组、格读数 6 行中的
  关键值、emitted、near Bézier 长度与解析极值、引号 CSV、
  SHA-256 空串/`abc` 已知向量。
- `review_fixture`：对冻结 `/workspace` 完整运行并断言四个回放
  退出 0、alpha 新侧偏差落在设计区间、beta > 3 mm、旧侧 < 0.10、
  备用格 cell2 残余、near 长度、最终处置字符串、40 s/256 MiB
  预算与报告产物存在。
- 原有 `bench_1/bench_2/grid_1/grid_2/tables` 五个 CTest 保持不变。

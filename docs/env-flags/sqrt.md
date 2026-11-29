# 平方根 (sqrt) 模块 ENV 调优开关

> 本文档收录 `sqrt` 模块所有 `GNFS_*` 运行时调优开关 / helper 的详细设计(算法、ENV 解析、bit-for-bit 保证、ROI、集成点、测试)。
>
> 返回: [ENV 开关模块导航](README.md)

---

## Hensel lift K-prime slot 并行 (GNFS_SQRT_HENSEL_THREADS)

**ENV `GNFS_SQRT_HENSEL_THREADS=N`** (2026-05-21 实施, default 1, range [1, hardware_concurrency * 2]):
Nguyen Hybrid algebraic sqrt 的 K=3 inert-prime slot 各自做 Hensel lift,
slot 之间相互独立 (embarrassingly parallel). N=1 (默认) 走 sequential per-slot
循环, 不创建 ThreadPool, 零开销保留原行为. N>=2 时把 K 个 slot dispatch 到
大小为 min(N, K) 的 ThreadPool, slot 之间靠 future 同步收口.

```bash
GNFS_SQRT_HENSEL_THREADS=1 ./gnfs <N>    # default sequential, zero overhead
GNFS_SQRT_HENSEL_THREADS=2 ./gnfs <N>    # 2 outer workers, inner_threads = hw / 2
GNFS_SQRT_HENSEL_THREADS=4 ./gnfs <N>    # 4 outer workers, inner_threads = hw / 3 (cap at K)
unset GNFS_SQRT_HENSEL_THREADS           # same as N=1
```

**并行模型**:
- Outer = `parallel_hensel_lift(slots, lift_one)` over K=3 inert-prime slots
- Inner = `hensel_lift_single_prime` 自身的 worker group (poly_mul_mod /
  compute_product_mod_parallel), 受 `inner_threads = hw / min(outer, K)` 限制
  保持 `outer * inner <= hw` 不超订. 关系乘积 `compute_product_mod_parallel`
  是自底向上的平衡乘积树 (2026-11-29 起; 此前按线程数切块、块内逐因子顺序
  累乘): 每层从当前层读相邻两个节点, 乘起来写进新的一层, 旧层随即释放,
  节点数逐层减半. 乘法分两种 (2026-11-30 起): 节点的每个系数都短于模数位数的
  一半时, 它是小系数节点, 两个小系数节点用 `poly_mul_small` 相乘, 即精确整数
  运算、按 f 降次、不对模数取模; 降次的每一步把元素乘上首项系数 f[d], 节点
  记下步数, 到根再乘回 f[d]^E 的逆元. 节点超出这个界后规范化到
  `[0, modulus)`, 之后用 `poly_mul_mod`. 低层节点的系数每层只增长一个因子的
  大小, 所以一棵树里只有顶部几层的节点是全尺寸的; 此前从第二层起几乎每个
  节点都是.
  线程: 每层的两两乘法用 `run_joined_worker_group` 并行, worker 只读当前层、
  各写新层的一个槽位, 线程数上限仍是 `inner_threads`; 因子数小于
  `threads * 50` 时单线程; 一层的节点对数乘以节点系数位数 (至少按 64 计) 低于
  `HenselSqrt::PRODUCT_TREE_SERIAL_WORK_BITS` (2^18) 时, 该层留在调用线程上.
  这个估计只依赖数据, 起不起线程不改变结果. verbose 下每个素数多打印两行:
  `[Hensel] Product tree: ... levels, ... ms`, 以及
  `[Hensel] Product tree levels: L0=<节点数>x<毫秒>ms(small=<小系数节点数>,full=<全尺寸节点数>,workers=<线程数>) L1=...`,
  后者逐层给出该层开始时的节点数、该层的耗时、其中小系数节点与全尺寸节点的
  数量, 以及相乘该层的线程数 (建叶与根的规范化不计入任何一层, 所以各层耗时
  之和小于整棵树的耗时). Nguyen 路线求出结果时 `HenselSqrt::compute()`
  在 `compute() total` 之后多打一行
  `[Hensel] compute() breakdown: product_tree=<毫秒>ms lifts=<毫秒>ms combine=<毫秒>ms`:
  三段依次是各素数乘积树之和、各素数乘积树之后到该 lift 返回的 Newton 提升
  之和 (含乘 f'(x)^2 与早期不变量检查)、从各槽位系数缩放到返回的 CRT 合并
  与符号搜索. `compute() total` 减去三段之和, 是 compute() 自身的预检、inert
  素数搜索, 以及每个 lift 在乘积树之前的部分. 这些行只增加计时输出, 不改变
  任何计算结果.
- Slot state pure-function: 每个 slot 独占 LiftResult buffer; lift_one 仅读
  shared ab_pairs / NumberField. CRT 在 outer 之后单线程 reduce.

**Bit-for-bit guarantee**: K 个 LiftResult 仅依赖 per-slot index + read-only
inputs, sequential 与 parallel 路径产物完全相同, downstream CRT/sign-search
输出 sqrt(N) 严格一致. 由 `tests/test_hensel_parallel.cpp` 强制覆盖 (N=1
vs N=2 / N=4 bit-for-bit assert). 环 $Z[x]/(f, p^{2^k})$ 的乘法可交换、可
结合, 所以乘积树与被替换的顺序累乘逐位相同; `tests/test_hensel_product_tree.cpp`
在若干素数、模数、次数与因子数下把它钉在测试里保留的顺序参照上. 小系数路径
不改变这一点: 缩放与逆元修正把元素还原, 惰性素数又不整除 f[d]; 同一个测试对
首一多项式与首项系数为 12、60 的多项式比较默认阈值的树、阈值取 0 的全模树与
顺序参照, 三者逐位相同.

**ROI 与定位**:
- 主要 ROI: 大 K 大 ab_pairs 时 Phase 7 wall-time 由 3 倍 single-prime
  lift 时间 → 1 倍 + tasking overhead. M5 P-core 三 lift 并发 ≈ 单 lift 时间
  (实测 small case 1ms 级别,大 case 待 stress 验证).
- ROI 主要在 50d+ stress 路径, 25d gate 多数情况下走 single-prime fallback
  (ab_pairs < 100 阈值), 不进入 Nguyen hybrid.
- Default OFF (N=1) 保证 zero behavior change for legacy callers, 仅当用户
  明确 opt-in 时启用.

**集成点** (commits `8feb2de` → `1cc8704`, 2026-05-21):
- `include/gnfs/sqrt/hensel_parallel.hpp` — `sqrt_hensel_threads()` env reader
  with `std::once_flag` cache + `parallel_hensel_lift<Slot, Func>` dispatcher
- `include/gnfs/sqrt/hensel_sqrt.hpp` — `compute_nguyen_hybrid` 初始 lift
  dispatch 通过 helper (替代旧 raw `std::thread`), inner thread budget
  recompute 基于 runtime outer count
- `tests/test_hensel_parallel.cpp` — 4 correctness (N=1 vs N=2/N=4 +
  small-ab_pairs fallback) + 2 env parsing + 1 perf info + 1 edge case
  (single-slot, empty-span)

---

## Couveignes pattern search 并行 (GNFS_COUVEIGNES_PARALLEL_THREADS)

**ENV `GNFS_COUVEIGNES_PARALLEL_THREADS=N`** (2026-05-22 实施, default 1, range [1, hardware_concurrency * 2]):
Couveignes algebraic sqrt 在 sign-pattern search 阶段穷举 2^16 = 65536 sign
patterns. 每个 pattern 的 verify (compute_candidate_signed_root +
quad-character filter check) 在 read-only shared state 下独立, 是
embarrassingly parallel. N=1 (默认) 走 sequential Gray-code 路径 (bit-for-bit
等同 Couveignes legacy 行为), 不创建 ThreadPool, 零开销. N>=2 时把
pattern range [start, end) 切 N 个 chunk 派发到 ThreadPool, 任一 worker
找到 first match 通过 `std::atomic<bool>` short-circuit signal 让其余
worker 提前退出, `std::atomic<uint64_t>` first_match 做 atomic-min
reduction 收最小匹配 index.

```bash
GNFS_COUVEIGNES_PARALLEL_THREADS=1 ./gnfs <N>   # default sequential, zero overhead
GNFS_COUVEIGNES_PARALLEL_THREADS=4 ./gnfs <N>   # 4 workers, partition 65536 范围
GNFS_COUVEIGNES_PARALLEL_THREADS=8 ./gnfs <N>   # 8 workers
unset GNFS_COUVEIGNES_PARALLEL_THREADS          # same as N=1
```

**"First valid pattern" 语义**:
- Sequential (N=1): 返回 scan 顺序的 first valid pattern (legacy Couveignes 行为)
- Parallel (N>=2): 返回 atomic-min observed match. 当 search space 仅含
  唯一 valid pattern 时, 与 sequential first-match 等价 (二者输出相同).
  多 valid pattern 场景下选择不严格 deterministic, 但保证返回的 pattern
  通过 verify_fn (语义正确, 仅位置选择有运行间差异).
- 调用方若需要严格确定的选择, 应自行调整 verify_fn 让仅 1 个 pattern 匹配.

**并行模型**:
- Outer = `parallel_pattern_search<VerifyFn>(start, end, verify_fn)` over
  K = end - start patterns (典型 K = 65536)
- Inner = `gnfs::util::ThreadPool` 大小为 min(N, K), 每 worker 各自扫
  ~K/N 连续 chunk, 每 iter 用 acquire load 检查 found_flag 提前退出
- Empty range / range == 1 / N == 1 都走 sequential 短路 (零 ThreadPool 开销)
- `verify_fn` 必须 thread-safe: 仅读 shared immutable state (weights,
  base CRT, expected residues), 不写 shared mutable. Per-thread scratch
  应该在 verify_fn 内 (thread_local 或 per-call 构造)

**Bit-for-bit guarantee** (N=1 path): N=1 sequential 路径 byte-identical
等同于原始 Gray-code loop 输出. N>=2 路径在 single-valid 场景下与 N=1
返回相同 pattern index; multi-valid 场景下返回任一 valid index (atomic-min
偏向最小观察值, 但跨 chunk 调度不严格 deterministic). 单元测试
`tests/test_couveignes_parallel.cpp` 16 个测试强制覆盖.

**ROI 与定位**:
- 主要 ROI: 50d+/60d Couveignes 兜底路径 (Nguyen Hybrid 失败时进入)
  的 sign search 阶段 wall-time 由 ~K 倍 single-verify 时间 → ~K/N + tasking
  overhead. perf-info 实测 65536 patterns + mock heavy verify: N=4 ≈ 2.77x
  N=1 (M5 10-core P-cores).
- ROI 主要在大 N stress 路径, 25d gate 走 Nguyen Hybrid first 不进入
  Couveignes search.
- Helper 仅是 standalone template, **不修改** `include/gnfs/sqrt/couveignes.hpp`
  主路径 (future-infra, 类似 W7 T2/T3 helper-only landings). 当用户决定
  wire-in Couveignes 主 search loop 时直接调用即可.

**集成点** (2026-05-22):
- `include/gnfs/sqrt/couveignes_parallel.hpp` — `couveignes_parallel_threads()`
  env reader with `std::once_flag` cache + `parallel_pattern_search<VerifyFn>`
  template dispatcher + `couveignes_parallel_threads_reset_env_cache_for_testing()`
  test hook + `parse_couveignes_parallel_threads_env()` strict numeric prefix
  validation (any non-digit after optional sign treated as invalid -> 1)
- `tests/test_couveignes_parallel.cpp` — 16 个测试 (5 env parsing /
  2 sequential / 4 parallel + atomic-min / 2 edge cases + reset / 1 perf info /
  1 single-pattern range / 1 dense-match)
- `CMakeLists.txt` / `scripts/test.sh` — 注册 instant tier, 60s timeout

**Default OFF (N=1)**: 任何 caller 不设 ENV 也不传 helper 调用时完全跑
历史 sequential 路径, 零行为变化. 仅 Couveignes 主路径 wire-in helper +
用户 explicit opt-in 时启用.

---

## Couveignes-Only Square Root (GNFS_FORCE_COUVEIGNES)

`GNFS_FORCE_COUVEIGNES=1` 让 `AlgebraicSqrt::compute()` 跳过 Hensel lifting，直接走
Couveignes 算法，用于验证 Couveignes 能独立承担完整的代数平方根阶段。默认先尝试
Hensel lifting，失败时才回退到 Couveignes。

- **取值与解析**：`AlgebraicSqrt::compute()` 每次调用时做整串比较，只有 `1` 生效。
- **默认值**：未设置，Hensel 优先。
- **对结果的影响**：改变算法路线。Hensel 失败时本来就会回退到 Couveignes，该变量只是
  去掉第一次尝试。两条路线都给出代数平方根模 $N$ 的值，仓库里没有测试断言两者逐位
  一致。
- **接入点**：`include/gnfs/sqrt/algebraic_sqrt.hpp` 的 `AlgebraicSqrt::compute()`。
- **测试**：`tests/test_couveignes_large_class_group.cpp` 的 `test_force_couveignes_env`
  只验证变量能写入并读回，没有调用 `compute()`；仓库里没有测试或 CI 步骤在
  `GNFS_FORCE_COUVEIGNES=1` 下运行。

---

## Couveignes Telemetry (GNFS_COUVEIGNES_VERBOSE)

`GNFS_COUVEIGNES_VERBOSE=1` 让 `AlgebraicSqrt::compute_couveignes()` 在 Couveignes 求解
结束后向 stderr 打印一行 `[Couveignes]` 指标，包括使用的素数数、因各种原因跳过的
素数数、尝试的符号模式数以及是否找到平方根。

- **取值与解析**：`compute_couveignes()` 每次调用时做整串比较，只有 `1` 生效。
- **默认值**：未设置，不输出。
- **对结果的影响**：只增加 stderr 输出，不改变结果。指标对象无论是否设置都会填充。
- **接入点**：`include/gnfs/sqrt/algebraic_sqrt.hpp` 的
  `AlgebraicSqrt::compute_couveignes()`；指标来自 `CouveignesSqrt::last_metrics()`。
- **测试**：没有测试设置该变量。

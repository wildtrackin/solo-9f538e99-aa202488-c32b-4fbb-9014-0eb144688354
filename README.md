# 晶圆热签核页 · Wafer Thermal Sign-off

热盘水冷偏侧散热不均场景的**晶圆签核服务**：对 `[0,1]²` 四区供 q 的稳态热方程做
基线最小二乘供功优化，并对“单区跳闸 + 余区补功”工单求全程满足芯温带的最小补功 β，
无解则弃片。提供中文签核网页与 JSON API，可通过 **Docker Compose** 一键启动。

## 题面金标准复算结果（N=64 细判，本实现实算）

| 场景 | 题面期望 | 本服务 N=64 实算 | 结论 |
|---|---:|---:|---|
| 基线 `(δ=0.2, M=14)` 签核值 = max 芯差 | `0.075` | `0.075281` | ✅ 签核 |
| `τ=0.8` 工单 `(k=3, e=0.35)` 最小 β | `1.90` | `1.89919` | ✅ |
| `τ=0.8` 工单 `(k=1, e=0.42)` 最小 β | `2.59` | `2.58599` | ✅（≤5e-3） |
| 基线 `(δ=0.1, M=9.5)` | `驳` | max 芯差 `0.11504 > 0.1` | ✅ 驳回，原态保留 |
| 基线 `(δ=0.2, M=9.5)` 签核值 | `0.115` | `0.115035` | ✅ 签核 |
| `(0.2,9.5)` 下上述两工单 | `全弃片` | β 上限均为 0 且区间无解 | ✅ 全弃片 |
| 热收支差 | `≤1e-7` | `~1e-13`（离散守恒） | ✅ |

N=32 对照网格同样展示（如 `0.07497 / 0.11414 / 1.9007 / 2.5829`），判定按题面
“32、64 格并显，按细判”以 64 格为准。`GET /api/acceptance` 会实时重算并返回
逐项 PASS/FAIL（页面打开即自动复算）。

## 快速启动

```bash
# 方式一：Docker Compose（推荐，评测入口）
docker compose up --build        # 页面与 API: http://localhost:8080
docker compose logs -f           # 查看启动/求解日志
docker compose down              # 停止（命名卷 wafer-signoff-data 保留签核记录）

# 方式二：本机直接构建运行（仅需 gcc + make + libc/libm/pthread）
make
./wafer-server --web web --data ./.wafer-data --port 8080
# 健康探针（Compose healthcheck 也用它）：
./wafer-server --health --port 8080
```

打开 <http://localhost:8080> 即为签核页：顶部自动运行金标准验收面板；
中部可填 δ/M 做基线签核、增删最多 8 张工单评估补功/弃片；底部为持久化签核记录。

## 自测与验证证据

```bash
bash scripts/selfcheck.sh         # 构建 + 金标准 API 断言 + 参数驳回 + 重启持久化 + RSS
```

脚本使用 Python 标准库（`python3 -I`），输出到 `$SOLO_CHECK_OUTPUT_DIR`
（或 `./evidence/check-output`），并把报告/日志归档到 `evidence/selfcheck/`。

## HTTP API

| 方法与路径 | 说明 |
|---|---|
| `GET /api/health` | 健康检查、网格与当前基线 |
| `GET /api/state` | 当前已签核基线摘要 |
| `GET /api/records` | 全部基线/工单记录（JSONL + 状态文件持久化） |
| `GET/POST /api/acceptance` | 实时复算题面全部金标准场景与公差判定 |
| `POST /api/baseline` | `{"delta":0.2,"M":14}` → 32/64 双格基线解 |
| `POST /api/orders` | `{"orders":[{"k":3,"tau":0.8,"e":0.35}, ...]}`（≤8 单） |

`/api/orders` 可选 `baseline_id`（引用历史签单）或内联
`"baseline":{"delta":..,"M":..}`；缺基线返回 `409 NO_BASELINE`。
参数越界（`δ≤0`、`0<M≤200` 之外、`k∉0..3`、`0<τ≤2`、`e≤0`、超过 8 单、
非法 JSON）返回 `400` 且**不改变当前状态**；细判芯差超 δ 的基线返回
`accepted:false` 且不覆盖当前有效基线（“驳回保原态”）。

### 基线响应关键字段

```json
{
  "ok": true, "kind": "baseline", "id": "BL-000001-...",
  "delta": 0.2, "M": 14, "accepted": true,
  "fine": { "grid": 64, "signed_value": 0.07528087766,
            "objective_J": 0.0008..., "q": [10.33, 6.55, 8.60, 4.69],
            "core_dev": [ ...16... ], "heat_balance_gap": 8.6e-14, ... },
  "coarse": { "grid": 32, ... }
}
```

工单响应中每张单含 `fine`(64) 与 `coarse`(32)：
`signed` 时给 `beta`（最小补功）、`worst_dev`（β 下全程最大芯差）、
`beta_cap = M − max_{j≠k} q*_j`、可行区间；`scrapped` 时给原因
（`no_feasible_beta` / `constant_violation`）与区间上下界。

## 数值方法（与题面逐条对应）

- **离散**：`N×N` 单元中心有限体积（N=32/64，h=1/N）。W 边界、象限边界、
  4×4 芯边界均落在网格面上；每芯含 `(N/8)²` 个单元，芯均值为面积平均。
- **k 与热流连续**：W 内 k=1、W 外 k=0.25；跨 k 界面用调和平均
  `k_f=2k₁k₂/(k₁+k₂)`（等距半单元下的通量连续等效）。
- **Robin 壁**：`−k∂u/∂n=h u`，x=0 取 h=2，y=0 取 h=1，x=1/y=1 取 h=0.5。
  边界面采用“半单元导热阻 + Robin 膜阻”串联的通量系数
  `c_b = h·h_cell·k/(k + h·h_cell/2)`，二阶精度且离散收支严格守恒。
- **稳态基线**：`A u = h² Z q`，CG + Jacobi 求 `A⁻¹` 的 4 个区基
  （启动时缓存）。`J(q)=h²Σ_{p∈W}(u_p−4)²` 是 q∈[0,M]⁴ 上的凸二次规划；
  枚举 3⁴=81 个界模式（自由/置 0/置 M）并解 4×4 驻点，取全局最优。
  签核值取最优点的 `max_c|ū_c−4|`，与 δ 比较作为签/驳闸门。
- **工单全程 β**：线性叠加。启动时用 Crank–Nicolson（dt=0.004，500 步到
  T=2，4 区并行 CG）预计算单位区阶跃的 16 芯响应 `R[z,t,c]`。对工单 `(k,τ,e)`：
  `D_c(t,β)=d_c − q*_k R[k,t,c] + β Σ_{j≠k}R[j,t,c]`，
  `|D|≤e` 对每个 `(t,c)` 都是 β 的线性不等式，求交得最小 β 并与
  `[0, M−max_{j≠k}q*_j]` 相交；再用原轨迹直接复核最大偏差。
  任意 `τ≤2` 都在缓存时间轴上切片，无需按请求重算瞬态。
- **热收支**：`|Σ_z q_z/4 − Σ_p (Au)_p|`（内部面严格抵消，只剩 Robin 壁项），
  量级 `1e-13`，远优于 `1e-7`。

## 资源约束

- 求解器为单一原生 C11 二进制（仅链接 libc/libm/libpthread），常驻 RSS ≈ 4–6 MiB
  （Compose 设 `mem_limit: 64m`）。
- 网格基与瞬态响应在启动时并行预计算（本机约 2–3 s，仅一次；healthcheck
  `start_period=30s`）；所有 API 请求只做 4×4 QP 与 16×时间轴区间交，
  实测单次 `/api/acceptance` 编排 < 1 ms（curl 全链路数十 ms），远低于 1.5 s。
- 无外部网络依赖、无 Python/Node 运行时依赖；Docker 多阶段构建，运行镜像为
  `debian:bookworm-slim` + 单个二进制 + 静态页。

## 持久化（重启仍留）

- `$WAFER_DATA_DIR`（容器内 `/data`，Compose 命名卷 `wafer-signoff-data`）：
  - `state.json`：当前有效基线（δ/M、id、32/64 的 q 与 16 芯偏差），原子替换；
  - `records.jsonl`：每次基线提交与工单评估的完整响应，逐行追加。
- 重启后 `/api/state`、`/api/records` 与基于活动基线的工单评估自动恢复
  （`scripts/selfcheck.sh` 含杀进程重启校验）。

## 目录

```
Dockerfile  docker-compose.yml  Makefile  README.md
src/thermal.h,thermal.c   数值核心：FV 矩阵/CG/基线 QP/工单 β/验收编排
src/json.h,json.c         零依赖 JSON 解析与输出缓冲
src/server.c              HTTP/1.1 服务、路由、校验、持久化、--health 探针
web/index.html styles.css app.js   中文签核页（金标准面板/基线/工单/记录）
scripts/selfcheck.sh verify_api.py verify_persist.py
evidence/                 自测日志与报告（运行 selfcheck 后生成）
```

# 验证证据汇总（Wafer 热签核页）

所有验证均在交付机（Linux x86_64, gcc 12.2 / glibc 2.36，与 Docker 构建基镜像
`gcc:12-bookworm` / `debian:bookworm-slim` 同版本）上实跑完成。

## 1. 自动化自测 `scripts/selfcheck.sh`（最终一次：SELFCHECK OK, rc=0）

- 原生 C11 干净构建（`make clean && make`，`-O2 -Wall -Wextra` 无警告）。
- `scripts/verify_api.py`（仅 Python 标准库，`python3 -I`）**36/36 全部 PASS**：
  - `/api/health`、首页与 `app.js` 静态服务；
  - 缺基线时 `POST /api/orders` → `409 NO_BASELINE`；
  - `(δ=0.2,M=14)` 基线签核，64 格签核值 `0.07528087766` ≈ 金标准 `0.075`（±5e-3）；
  - 金标准两单 `τ=0.8`：`(k=3,e=0.35) β=1.899186119` ≈ `1.90`；
    `(k=1,e=0.42) β=2.58599384` ≈ `2.59`（均在 ±5e-3 内），且 β* 下全程最大芯差
    恰为 `0.35000 / 0.42000`（约束生效且满足）；
  - `(δ=0.1,M=9.5)` 驳回（64 格 max 芯差 `0.1150352871 > 0.1`），且不改变活动基线；
  - `(δ=0.2,M=9.5)` 签核 `0.1150352871` ≈ `0.115`（±5e-3）；
  - 同一两单在 M=9.5 下 `all_scrapped=true`、两单均 `scrapped`（β 上限 0，区间无解）；
  - `/api/acceptance` `all_pass=true`、`tight_5e-3_pass=true`；
  - 12 类越界/非法请求全部 `400` 且状态不变；非法 JSON `400`；
  - 每次 API 调用耗时 ~1 ms（≪ 1.5 s）；服务进程 `VmRSS≈3.6 MB`（≪ 64 MiB）；
  - 热收支差 `~8.6e-14`（≤ 1e-7）。
- **重启持久化**：杀掉服务进程、用同一 `--data` 目录重启后，
  `scripts/verify_persist.py` 4/4 PASS：活动基线 `BL-000004-... (δ=0.2,M=9.5)`
  及其 q/dev 恢复、`records.jsonl` 5 条记录（BL/OD 单号齐全）、重启后金标准仍全过。

原始日志：`verify.log`、`persist.log`、`verify-report.json`、`server.log`、`SUMMARY.txt`。

## 2. 真实 DOM 冒烟（jsdom 24 加载由本服务托管的页面，零页面错误）

- `dom-smoke.log`（首轮）：验收面板 7/7 PASS、徽标“金标准全部通过”、页面含实算值
  `0.07528`；交互提交基线渲染“已签核”、16 个芯热力格、4 条 q 柱；默认两金标准单
  评估得 `β*=1.8992 / 2.5860`，worst=e；记录表渲染。
- `dom-smoke2.log`（全状态机）：`(0.1,9.5)` 显示“驳回 REJECT”且活动基线保持“无”；
  无基线时工单返回 409 并弹出中文错误；`(0.2,14)` 签+工单可签；`(0.2,9.5)` 签后
  两单显示“全部弃片（no_feasible_beta）”，区间诊断 `[1.735,0] cap=0`、
  `[2.838,0] cap=0`；记录 5 行；`page errors: none`。
- `node --check web/app.js` 语法通过（过程中发现并修复了两个会导致整页脚本失效的
  模板/字段访问问题与一个缺失的按钮 id）。
- `dom-bootstrap.log`：服务端把启动时实算的验收报告注入首页
  `<script id="acceptance-bootstrap" type="application/json">`；jsdom 加载后
  引导数据 `all_pass=true`，面板立即渲染 7/7 PASS，无页面错误。`curl /` 得到的
  HTML 中可直接检索到实算金标数值 `0.07528087766 / 0.1150352871 /
  1.899186119 / 2.58599384`（不执行 JS 的客户端也能读到）。

## 3. 内存/未定义行为

- 以 `-fsanitize=address,undefined -g -O1` 构建的二进制跑完整 `verify_api.py`
  （35/35）与 4 区并行瞬态预计算：日志无任何 `AddressSanitizer` /
  `runtime error` 诊断（见 `asan-ubsan.log`；插桩启动 ~12.5 s，发布版 ~2.8 s）。

## 4. 容器化校验

- 本机无 Docker daemon / socket，未能实际 `docker build`；已用独立
  Docker Compose v2.29.7 执行 `docker compose config` 校验
  `docker-compose.yml`：YAML 合法，`mem_limit=67108864`（64 MiB）、
  `pids_limit=128`、端口 `8080:8080`、命名卷 `wafer-signoff-data:/data`、
  healthcheck `["CMD","/app/wafer-server","--health"]` 均正确解析。
- 构建命令与本机 `make` 完全一致（gcc 12.2）；二进制仅 NEEDED `libm.so.6`、
  `libc.so.6`，`debian:bookworm-slim` 自带；`/app/wafer-server --health`
  探针实测：存活端口 rc=0、关闭端口 rc=1、`PORT` 环境变量模式 rc=0
  （与 Compose HEALTHCHECK 一致）。
- 评测环境执行 `docker compose up --build` 即得到 `http://localhost:8080`
  签核页与 API；容器内服务在监听前完成 32/64 网格预计算（约 3 s，
  healthcheck `start_period=30s` 兜底）。

## 5. 金标准对照（N=64 细判，发布二进制）

| 题面 | 期望 | 实算 | 差 |
|---|---:|---:|---:|
| 签核值 (0.2,14) | 0.075 | 0.07528087766 | +2.8e-4 |
| β (k=3,e=0.35,τ=0.8) | 1.90 | 1.899186119 | −8.1e-4 |
| β (k=1,e=0.42,τ=0.8) | 2.59 | 2.58599384 | −4.0e-3 |
| 签核值 (0.2,9.5) | 0.115 | 0.1150352871 | +3.5e-5 |
| (0.1,9.5) | 驳回 | maxdev 0.1150 > 0.1 | 裁决一致 |
| (0.2,9.5) 两工单 | 全弃片 | 两单 scrapped（cap=0） | 裁决一致 |
| 热收支差 | ≤1e-7 | 8.6e-14 | 达标 |

四项数值均落在题面括号公差 `±5e-3` 内；`±0.03` 宽松判定亦全部通过。

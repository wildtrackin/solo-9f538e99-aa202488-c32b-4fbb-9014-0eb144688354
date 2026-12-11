#!/usr/bin/env python3
"""End-to-end API verification for the wafer sign-off service (stdlib only).

Usage: verify_api.py BASE_URL [--pid SERVER_PID] [--report REPORT.json]
Exit code 0 iff every check passes.
"""
import argparse
import json
import os
import sys
import time
import urllib.request
import urllib.error

GOLD = {
    "sign_02_14": 0.075,
    "sign_02_95": 0.115,
    "beta_k3": 1.90,
    "beta_k1": 2.59,
    "tol_tight": 5e-3,
    "tol_loose": 0.03,
    "heat": 1e-7,
    "time_s": 1.5,
    "rss_kib": 65536,
}

results = []


def check(name, ok, detail=""):
    results.append({"name": name, "pass": bool(ok), "detail": str(detail)})
    print(f"[{'PASS' if ok else 'FAIL'}] {name}  {detail}")


def request(base, method, path, body=None, raw=None, timeout=20):
    url = base.rstrip("/") + path
    data = None
    headers = {"Accept": "application/json"}
    if raw is not None:
        data = raw.encode("utf-8")
        headers["Content-Type"] = "application/json"
    elif body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    t0 = time.perf_counter()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            payload = resp.read().decode("utf-8")
            dt = time.perf_counter() - t0
            return resp.status, json.loads(payload) if payload else None, dt, None
    except urllib.error.HTTPError as e:
        payload = e.read().decode("utf-8")
        dt = time.perf_counter() - t0
        try:
            parsed = json.loads(payload)
        except Exception:
            parsed = None
        return e.code, parsed, dt, payload[:200]
    except Exception as e:  # connection errors etc.
        return 0, None, time.perf_counter() - t0, repr(e)


def approx(a, b, tol):
    return a is not None and abs(float(a) - float(b)) <= tol


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("--pid", type=int, default=0)
    ap.add_argument("--report", default="")
    args = ap.parse_args()
    base = args.base

    # 0. health + page
    st, h, dt, err = request(base, "GET", "/api/health")
    check("health 200 ok", st == 200 and h and h.get("ok") is True, f"status={st} {err or ''}")
    st, page, _, _ = request(base, "GET", "/", raw=None)
    # root is HTML, not JSON; do a raw fetch
    try:
        with urllib.request.urlopen(base.rstrip("/") + "/", timeout=10) as r:
            html = r.read().decode("utf-8")
        check("sign-off page served", r.status == 200 and "晶圆热签核页" in html, f"{len(html)} bytes")
    except Exception as e:
        check("sign-off page served", False, repr(e))
    try:
        with urllib.request.urlopen(base.rstrip("/") + "/app.js", timeout=10) as r:
            js = r.read().decode("utf-8")
        check("app.js served", r.status == 200 and "loadAcceptance" in js, f"{len(js)} bytes")
    except Exception as e:
        check("app.js served", False, repr(e))

    # 1. orders before any baseline -> 409 NO_BASELINE
    st, d, dt, raw = request(base, "POST", "/api/orders",
                             body={"orders": [{"k": 3, "tau": 0.8, "e": 0.35}]})
    check("missing baseline rejected 409", st == 409 and d and d.get("code") == "NO_BASELINE",
          f"status={st} code={d.get('code') if d else raw}")

    # 2. baseline (0.2,14)
    active14 = None
    st, b14, dt, _ = request(base, "POST", "/api/baseline", body={"delta": 0.2, "M": 14})
    ok = (st == 200 and b14 and b14.get("accepted") is True and
          approx(b14["fine"]["signed_value"], GOLD["sign_02_14"], GOLD["tol_tight"]))
    check("baseline (0.2,14) signed s64≈0.075 (±5e-3)", ok,
          f"status={st} accepted={b14.get('accepted') if b14 else None} "
          f"s64={b14['fine']['signed_value'] if b14 else None} dt={dt*1000:.1f}ms")
    check("baseline call <1.5s", dt < GOLD["time_s"], f"{dt:.3f}s")
    if b14:
        check("heat balance ≤1e-7 (14)", b14["fine"]["heat_balance_gap"] <= GOLD["heat"],
              f"gap={b14['fine']['heat_balance_gap']:.2e}")
        check("q has 4 finite values", len(b14["fine"]["q"]) == 4 and
              all(0 <= q <= 14 + 1e-9 for q in b14["fine"]["q"]),
              "q=" + ",".join(f"{q:.3f}" for q in b14["fine"]["q"]))
        active14 = b14["active_id"]

    # 3. gold orders against active (0.2,14)
    gold_orders = {"orders": [
        {"k": 3, "tau": 0.8, "e": 0.35},
        {"k": 1, "tau": 0.8, "e": 0.42},
    ]}
    st, o14, dt, _ = request(base, "POST", "/api/orders", body=gold_orders)
    check("gold orders 200", st == 200 and o14 and len(o14.get("orders", [])) == 2, f"status={st}")
    check("orders call <1.5s", dt < GOLD["time_s"], f"{dt:.3f}s")
    if o14 and len(o14["orders"]) == 2:
        o3, o1 = o14["orders"][0]["fine"], o14["orders"][1]["fine"]
        check("order (k=3,e=.35) β≈1.90 (±5e-3)",
              o3["status"] == "signed" and approx(o3["beta"], GOLD["beta_k3"], GOLD["tol_tight"]),
              f"beta={o3.get('beta')} worst={o3.get('worst_dev')}")
        check("order (k=1,e=.42) β≈2.59 (±5e-3)",
              o1["status"] == "signed" and approx(o1["beta"], GOLD["beta_k1"], GOLD["tol_tight"]),
              f"beta={o1.get('beta')} worst={o1.get('worst_dev')}")
        check("verified band holds at β*",
              o3.get("worst_dev", 9) <= 0.35 + 1e-6 and o1.get("worst_dev", 9) <= 0.42 + 1e-6,
              f"worst3={o3.get('worst_dev'):.5f} worst1={o1.get('worst_dev'):.5f}")

    # 4. rejected baseline (0.1,9.5) must not change active
    st, br, dt, _ = request(base, "POST", "/api/baseline", body={"delta": 0.1, "M": 9.5})
    check("baseline (0.1,9.5) rejected",
          st == 200 and br and br.get("accepted") is False and br["fine"]["signed_value"] > 0.1,
          f"accepted={br.get('accepted') if br else None} s64={br['fine']['signed_value'] if br else None}")
    check("rejection keeps original active baseline",
          br and br.get("active_changed") is False and br.get("active_id") == active14,
          f"active_id={br.get('active_id') if br else None} vs {active14}")

    # 5. signed baseline (0.2,9.5)
    st, b95, dt, _ = request(base, "POST", "/api/baseline", body={"delta": 0.2, "M": 9.5})
    check("baseline (0.2,9.5) signed s64≈0.115 (±0.03)",
          st == 200 and b95 and b95.get("accepted") is True and
          approx(b95["fine"]["signed_value"], GOLD["sign_02_95"], GOLD["tol_loose"]),
          f"s64={b95['fine']['signed_value'] if b95 else None}")
    check("baseline (0.2,9.5) tight ±5e-3",
          b95 and approx(b95["fine"]["signed_value"], GOLD["sign_02_95"], GOLD["tol_tight"]),
          f"s64={b95['fine']['signed_value'] if b95 else None}")

    # 6. same gold orders under M=9.5 -> all scrapped
    st, o95, dt, _ = request(base, "POST", "/api/orders", body=gold_orders)
    check("orders under (0.2,9.5) all scrapped",
          st == 200 and o95 and o95.get("all_scrapped") is True and
          all(o["fine"]["status"] == "scrapped" for o in o95.get("orders", [])),
          f"all_scrapped={o95.get('all_scrapped') if o95 else None} "
          + ",".join(f"k{o['k']}:{o['fine']['status']}" for o in (o95.get('orders') if o95 else [])))

    # 7. acceptance endpoint
    st, acc, dt, _ = request(base, "GET", "/api/acceptance")
    check("/api/acceptance all_pass", st == 200 and acc and acc.get("all_pass") is True,
          f"all_pass={acc.get('all_pass') if acc else None} tight={acc.get('tight_5e-3_pass') if acc else None}")
    check("acceptance tight 5e-3", acc and acc.get("tight_5e-3_pass") is True, "")

    # 8. parameter validation -> 400, state preserved
    bad_baseline = [
        ({"delta": 0, "M": 14}, "delta=0"),
        ({"delta": -0.2, "M": 14}, "delta<0"),
        ({"delta": 0.2, "M": 0}, "M=0"),
        ({"delta": 0.2, "M": 200.01}, "M>200"),
        ({"delta": "x", "M": 14}, "delta string"),
    ]
    for body, label in bad_baseline:
        st, d, _, _ = request(base, "POST", "/api/baseline", body=body)
        check(f"validate baseline {label} ->400", st == 400 and d and d.get("ok") is False, f"status={st}")
    bad_orders = [
        ({"orders": []}, "empty"),
        ({"orders": [{"k": 0, "tau": 1, "e": 1}] * 9}, "9 tickets"),
        ({"orders": [{"k": 4, "tau": 1, "e": 1}]}, "k=4"),
        ({"orders": [{"k": 0, "tau": 0, "e": 1}]}, "tau=0"),
        ({"orders": [{"k": 0, "tau": 2.1, "e": 1}]}, "tau>2"),
        ({"orders": [{"k": 0, "tau": 1, "e": 0}]}, "e=0"),
        ({"orders": [{"k": 1.5, "tau": 1, "e": 1}]}, "k non-integer"),
    ]
    for body, label in bad_orders:
        st, d, _, _ = request(base, "POST", "/api/orders", body=body)
        check(f"validate orders {label} ->400", st == 400 and d and d.get("ok") is False, f"status={st}")
    st, d, _, raw = request(base, "POST", "/api/baseline", raw="{not json")
    check("malformed JSON ->400", st == 400, f"status={st}")

    # state still points at (0.2,9.5)
    st, s, _, _ = request(base, "GET", "/api/state")
    check("active remains (0.2,9.5) after invalid calls",
          s and s.get("active") and abs(s["active"]["delta"] - 0.2) < 1e-12 and
          abs(s["active"]["M"] - 9.5) < 1e-9,
          f"active={s.get('active') if s else None}")
    st, recs, _, _ = request(base, "GET", "/api/records")
    check("records log readable and non-empty", st == 200 and recs and recs.get("count", 0) >= 5,
          f"count={recs.get('count') if recs else None}")

    # 9. memory
    if args.pid and os.path.exists(f"/proc/{args.pid}/status"):
        rss = None
        for line in open(f"/proc/{args.pid}/status"):
            if line.startswith("VmRSS:"):
                rss = int(line.split()[1])
        check("server RSS < 64 MiB", rss is not None and rss < GOLD["rss_kib"], f"VmRSS={rss} kB")

    passed = sum(1 for r in results if r["pass"])
    total = len(results)
    summary = {"base": base, "passed": passed, "total": total,
               "all_pass": passed == total, "checks": results}
    if args.report:
        with open(args.report, "w", encoding="utf-8") as f:
            json.dump(summary, f, ensure_ascii=False, indent=2)
    print(f"\n==== {passed}/{total} checks passed ; all_pass={summary['all_pass']} ====")
    return 0 if summary["all_pass"] else 1


if __name__ == "__main__":
    sys.exit(main())

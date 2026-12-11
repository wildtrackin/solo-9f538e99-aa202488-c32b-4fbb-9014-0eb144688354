#!/usr/bin/env python3
"""Post-restart persistence check: active baseline and record log survive."""
import json
import sys
import urllib.request


def get(base, path):
    with urllib.request.urlopen(base.rstrip("/") + path, timeout=15) as r:
        return json.loads(r.read().decode("utf-8"))


def main():
    base = sys.argv[1]
    ok = True
    s = get(base, "/api/state")
    a = s.get("active")
    cond = bool(a) and abs(a["delta"] - 0.2) < 1e-12 and abs(a["M"] - 9.5) < 1e-9 and \
        abs(a["signed_value_64"] - 0.115) < 0.03
    print(f"[{'PASS' if cond else 'FAIL'}] active baseline restored after restart: {a}")
    ok &= cond

    recs = get(base, "/api/records")
    ids = [r.get("id") for r in recs.get("records", [])]
    cond = recs.get("count", 0) >= 5 and any(str(i).startswith("BL-") for i in ids) and \
        any(str(i).startswith("OD-") for i in ids)
    print(f"[{'PASS' if cond else 'FAIL'}] record log persisted ({recs.get('count')} records): {ids[:4]}...")
    ok &= cond

    sid = a.get("id") if a else None
    cond = bool(sid) and str(sid).startswith("BL-")
    print(f"[{'PASS' if cond else 'FAIL'}] active baseline id preserved after restart: {sid}")
    ok &= cond

    acc = get(base, "/api/acceptance")
    cond = acc.get("all_pass") is True and acc.get("tight_5e-3_pass") is True
    print(f"[{'PASS' if cond else 'FAIL'}] solver still golden after restart "
          f"(all_pass={acc.get('all_pass')}, tight={acc.get('tight_5e-3_pass')})")
    ok &= cond
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

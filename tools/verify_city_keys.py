"""Check every generated city key against the weather provider.

Run after build_city_keys.py; the provider throttles rapid requests, so each
lookup is spaced out and a 403 is retried twice.
"""
import json
import re
import sys
import time
import urllib.request

FILE = "C:/Users/iceyou/WorkBuddy/GPT/AMOLED-Media-Project-0.9.12/city_keys.txt"
API = "http://t.weather.sojson.com/api/weather/city/%s"


def lookup(key):
    for attempt in range(3):
        try:
            with urllib.request.urlopen(API % key, timeout=12) as response:
                return json.loads(response.read().decode("utf-8"))
        except Exception as error:  # noqa: BLE001 - 403 means "slow down"
            if attempt == 2:
                return {"status": -1, "message": str(error)}
            time.sleep(4)
    return {"status": -1, "message": "retries exhausted"}


def main():
    rows = []
    for line in open(FILE, encoding="utf-8"):
        match = re.match(r'\s*\{"([^"]+)",\s*"?(\d*)"?\},', line)
        if match and match.group(2):
            rows.append((match.group(1), match.group(2)))

    bad = 0
    for name, key in rows:
        data = lookup(key)
        city = (data.get("cityInfo") or {}).get("city", "")
        core = name.rstrip("市")
        ok = data.get("status") == 200 and (core in city or city.rstrip("市") in core)
        if not ok:
            bad += 1
            print("BAD %s %s -> %s %s" % (name, key, city or data.get("message"), data.get("status")),
                  flush=True)
        time.sleep(2.0)
    print("checked=%d bad=%d" % (len(rows), bad), flush=True)


if __name__ == "__main__":
    sys.exit(main())

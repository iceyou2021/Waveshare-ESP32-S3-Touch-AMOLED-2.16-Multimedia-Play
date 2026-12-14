"""Generate 中国天气网 city keys for the cities listed in media_settings.c.

The weather page used to call api.open-meteo.com, which is unreachable from
mainland China.  The replacement provider (t.weather.sojson.com) is keyed by
the 中国天气网 city id, so the fixed city table needs one id per row.

The province / city / district lists under weather.com.cn/data/list3 are the
authoritative source for those ids.  Run this once, paste the printed table.
"""
import re
import sys
import time
import urllib.request

SOURCE = "C:/Users/iceyou/WorkBuddy/GPT/AMOLED-Media-Project-0.9.12/firmware/main/media_settings.c"
BASE = "https://www.weather.com.cn/data/list3/city%s.xml"


def fetch(suffix):
    for attempt in range(3):
        try:
            with urllib.request.urlopen(BASE % suffix, timeout=10) as response:
                return response.read().decode("utf-8", "replace")
        except Exception as error:  # noqa: BLE001 - retry any transport error
            if attempt == 2:
                print("fetch %s failed: %s" % (suffix, error), file=sys.stderr)
                return ""
            time.sleep(1)
    return ""


def entries(suffix):
    text = fetch(suffix)
    found = []
    for item in text.split(","):
        code, _, name = item.partition("|")
        code = code.strip()
        name = name.strip()
        if len(code) >= 2 and name:
            # Some responses carry a stray multi-byte fragment; keep CJK only.
            name = re.sub(r"[^\u4e00-\u9fff]", "", name)
            if name:
                found.append((code, name))
    return found


def main():
    with open(SOURCE, encoding="utf-8") as handle:
        body = handle.read()
    table = body.split("static const weather_city_t cities[] = {", 1)[1].split("};", 1)[0]
    names = re.findall(r'\{"([^"]+)",', table)
    print("cities in table: %d" % len(names), file=sys.stderr)

    provinces = entries("")
    city_of = {}
    for province_code, province_name in provinces:
        for city_code, city_name in entries(province_code):
            city_of.setdefault(city_name, city_code)
    print("city entries: %d" % len(city_of), file=sys.stderr)

    resolved = {}
    for name in names:
        code = city_of.get(name)
        if not code:
            print("MISS city %s" % name, file=sys.stderr)
            continue
        districts = entries(code)
        if not districts:
            print("MISS district %s (%s)" % (name, code), file=sys.stderr)
            continue
        district = districts[0][0]
        if len(district) != 6:
            print("BAD district %s -> %s" % (name, district), file=sys.stderr)
            continue
        resolved[name] = "101" + district

    for name in names:
        print('    {"%s", %s},' % (name, resolved.get(name, '""')))
    print("resolved %d/%d" % (len(resolved), len(names)), file=sys.stderr)


if __name__ == "__main__":
    main()

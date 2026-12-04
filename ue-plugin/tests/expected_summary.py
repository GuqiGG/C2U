"""Prints the same summary as scene_reader_test.cpp, from the Rust side's JSON output.

run_tests.ps1 diffs the two to check the C++ reader decodes .c2u files exactly
like the Rust writer meant them.
"""
import json
import sys

s = json.load(open(sys.argv[1], encoding="utf-8"))
m = s["meta"]
print(f"map={m['map_name']}")
print("tick_rate=%g first_tick=%d last_tick=%d" % (m["tick_rate"], m["first_tick"], m["last_tick"]))
print(f"server={m['server_name'] if m['server_name'] is not None else '<none>'}")
print(f"weapons={len(s['weapons'])} players={len(s['players'])} events={len(s['events'])}")
for p in s["players"]:
    print(f"player steamid={p['steamid']} samples={len(p['ticks'])}")
if s["players"] and len(s["players"][0]["ticks"]) > 1000:
    p, i = s["players"][0], 1000
    x, y, z = p["position"][i]
    print("p0[1000] tick=%d pos=%.3f,%.3f,%.3f yaw=%.3f pitch=%.3f hp=%d team=%d weapon=%d alive=%d"
          % (p["ticks"][i], x, y, z, p["yaw"][i], p["pitch"][i], p["health"][i], p["team"][i], p["weapon"][i],
             int(p["alive"][i])))
for e in s["events"]:
    if e["name"] == "smokegrenade_detonate":
        pos, user = e["fields"].get("position"), e["fields"].get("user_name")
        if isinstance(pos, list):
            print("smoke tick=%d pos=%.3f,%.3f,%.3f user_is_str=%d" % (e["tick"], *pos, isinstance(user, str)))
        break
for e in s["events"]:
    if e["name"] == "player_death":
        f = e["fields"]
        hs, dmg, dist = f.get("headshot"), f.get("dmg_health"), f.get("distance")
        print("death tick=%d headshot=%d dmg=%d distance=%.3f" % (
            e["tick"], hs is True, dmg if isinstance(dmg, int) and not isinstance(dmg, bool) else -1,
            dist if isinstance(dist, float) else -1.0))
        break

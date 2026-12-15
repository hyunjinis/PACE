import os
import sys
import time
from datetime import datetime

ROOT = "/proc/oslab"
MAX_CREDIT = 10125000
PERIOD_MS = 100
LINK = MAX_CREDIT * 8 / PERIOD_MS / 1000
ACTIVE_BYTES = 12500
targets = {int(size): int(rate) for size, rate in (arg.split("=") for arg in sys.argv[1:])}
total = max(LINK, sum(targets.values()))
mins = {size: int(rate * 1000 / total) for size, rate in targets.items()}
if total > LINK:
    for size in sorted(targets, key=lambda size: targets[size] * 1000 / total - mins[size], reverse=True)[:1000 - sum(mins.values())]:
        mins[size] += 1
print(f"LINK {LINK:.0f} Mbps", {size: (targets[size], mins[size], mins[size] * LINK / 1000) for size in sorted(mins, reverse=True)}, flush=True)


def read(path):
    with open(path) as f:
        return int(f.read())


def write(path, value):
    with open(path, "w") as f:
        f.write(str(value))


last = None
used = {}
while True:
    try:
        sizes = {}
        now = {}
        for vif in os.listdir(ROOT):
            sizes[vif] = read(f"{ROOT}/{vif}/image_size")
            with open(f"{ROOT}/{vif}/ifname") as f:
                now[vif] = read(f"/sys/class/net/{f.read().strip()}/statistics/rx_bytes")
        active = {vif for vif in now if now[vif] - used.get(vif, now[vif]) > ACTIVE_BYTES}
        used = now

        if (sizes, active) != last:
            ranks = sorted(mins) if mins else sorted(set(sizes.values()))
            min_rate = {vif: mins.get(size, 0) if vif in active else 0 for vif, size in sizes.items()}
            total = sum(min_rate.values())
            for vif, size in sizes.items():
                max_rate = 1000 - (total - min_rate[vif]) if total else 0
                write(f"{ROOT}/{vif}/min_credit", min_rate[vif])
                write(f"{ROOT}/{vif}/max_credit", max_rate)
                write(f"{ROOT}/{vif}/weight", (ranks.index(size) + 1 if size in ranks else 1))
                print(datetime.now().strftime("%H:%M:%S.%f")[:-3], vif, size, (ranks.index(size) + 1 if size in ranks else 1), min_rate[vif], max_rate, flush=True)
            last = (sizes, active)
    except FileNotFoundError:
        last = None

    time.sleep(0.1)

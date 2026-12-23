import math
import os
import time
from datetime import datetime

ROOT = "/proc/oslab"
MAX_RATE = 10125000
PERIOD_MS = 100
LINK = MAX_RATE * 8 / PERIOD_MS / 1000
ACTIVE_BYTES = 12500
PAYLOAD = 1410
HEADER = 104
MSG_SIZE = 1048576
DELTA_Q = 0


def rmin(latency_ms):
    wire = MSG_SIZE + math.ceil(MSG_SIZE / PAYLOAD) * HEADER
    return math.ceil(8 * wire / (latency_ms / 1000 - DELTA_Q) / 1e6)


def read(path):
    with open(path) as f:
        return int(f.read())


def write(path, value):
    with open(path, "w") as f:
        f.write(str(value))


print(f"LINK {LINK:.0f} Mbps", flush=True)
last = None
used = {}
while True:
    try:
        sizes = {}
        targets = {}
        now = {}
        for vif in os.listdir(ROOT):
            sizes[vif] = read(f"{ROOT}/{vif}/image_size")
            latency = read(f"{ROOT}/{vif}/latency")
            targets[vif] = max(read(f"{ROOT}/{vif}/bandwidth"), rmin(latency) if latency else 0)
            with open(f"{ROOT}/{vif}/ifname") as f:
                now[vif] = read(f"/sys/class/net/{f.read().strip()}/statistics/rx_bytes")
        active = {vif for vif in now if now[vif] - used.get(vif, now[vif]) > ACTIVE_BYTES}
        used = now

        if (sizes, targets, active) != last:
            total = max(LINK, sum(targets.values()))
            mins = {vif: math.ceil(rate * 1000 / total) for vif, rate in targets.items()}
            if sum(mins.values()) > 1000:
                mins = {vif: int(rate * 1000 / total) for vif, rate in targets.items()}
                for vif in sorted(targets, key=lambda vif: targets[vif] * 1000 / total - mins[vif], reverse=True)[:1000 - sum(mins.values())]:
                    mins[vif] += 1
            ranks = sorted(set(size for size in sizes.values() if size))
            min_rate = {vif: mins[vif] if vif in active else 0 for vif in sizes}
            total = sum(min_rate.values())
            for vif, size in sizes.items():
                max_rate = 1000 - (total - min_rate[vif]) if total else 0
                write(f"{ROOT}/{vif}/min_rate", min_rate[vif])
                write(f"{ROOT}/{vif}/max_rate", max_rate)
                write(f"{ROOT}/{vif}/weight", (ranks.index(size) + 1 if size in ranks else 1))
                print(datetime.now().strftime("%H:%M:%S.%f")[:-3], vif, size, targets[vif], (ranks.index(size) + 1 if size in ranks else 1), min_rate[vif], max_rate, flush=True)
            last = (sizes, targets, active)
    except FileNotFoundError:
        last = None

    time.sleep(0.1)

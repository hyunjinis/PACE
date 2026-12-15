# PACE on Jetson Orin Nano (Linux 5.15.148-tegra)

이 저장소는 NVIDIA Jetson Linux 5.15.148 커널 소스에 PACE의 브리지 훅을 넣은 것입니다.
PACE 구성 요소 중 이 저장소에 들어 있는 것은 다음과 같습니다.

| 구성 요소 | 위치 | 설명 |
|---|---|---|
| 브리지 훅 | `net/bridge/br_pace.c`, `br_if.c`, `br_input.c`, `br_private.h`, `Makefile` | 포트 추가/삭제, 패킷 수신 시 PACE Driver 호출 |
| PACE Driver | `net/bridge/pace/pace_driver.c` | qCon credit 스케줄러 + `/proc/oslab` 인터페이스 (`pace.ko`) |
| Priority Mapper | `tools/pace/priority_mapper.py` | `image_size` 순위로 weight, 요구 속도로 min/max를 `/proc/oslab`에 기록 |
| 실험 스크립트 | `tools/pace/pace_event.sh` | Pod 생성 시 netperf 시작, 처리량(vnstat)과 CPU(mpstat) 수집 |

수정된 kubelet(관리 대상 Pod의 이미지 크기를 `/proc/oslab/vif<N>/image_size`에 기록)은 [kuber-orin](https://github.com/hyunjinis/kuber-orin)에 있습니다.

## 어떤 Pod에 vif가 생기나

`kubectl apply -f pod.yaml`처럼 Pod를 만들면 vif가 자동으로 생깁니다. 사용자가 따로 할 일은 없습니다.

1. CNI(flannel)가 Pod의 veth를 `cni0` 브리지에 붙이면, PACE Driver가 그 포트에 `/proc/oslab/vif<N>`을 자동으로 만듭니다.
   - `cni0`이 아닌 브리지의 포트에는 vif를 만들지 않습니다. 예: Jetson USB 네트워크(`l4tbr0`의 usb0/usb1)
2. kubelet은 **관리 대상 Pod**에 대해서만 그 vif에 `image_size`(와 annotation 값)를 씁니다. 이전 `SetNeconPod`와 같은 조건입니다.
   - 관리 대상: Pod 네트워크를 쓰고(hostNetwork 아님) namespace가 `kube-system`이 아닌 Pod
3. Pod가 삭제되어 veth가 브리지에서 빠지면 vif도 자동으로 지워집니다.

워커에 coredns처럼 Pod 네트워크를 쓰는 kube-system Pod가 있으면, 그 Pod에도 vif가 생기고 `image_size`는 0으로 남습니다. 이전 rpi 코드와 같은 동작입니다. 확인 방법:

```bash
kubectl get pods -n kube-system -o wide | grep -v "<none>"
```

pace.ko를 로드하면 이미 `cni0`에 붙어 있는 포트에도 vif가 만들어집니다. 다만 그 Pod들의 `image_size`는 컨테이너가 다시 시작될 때까지 0입니다. 실험은 **pace.ko 로드 → Pod 생성** 순서로 하세요.

## /proc 인터페이스

```
/proc/oslab/vif<N>/
  ifname            r   호스트 쪽 인터페이스 이름 (예: veth1a2b3c4d)
  image_size        rw  컨테이너 이미지 크기 (bytes, kubelet이 기록)
  weight            rw  가중치 (기본 1)
  min_rate          rw  최소 속도, MAX_CREDIT 대비 1/1000 (0 = 미설정)
  max_rate          rw  최대 속도, MAX_CREDIT 대비 1/1000 (0 = 미설정)
  remaining_credit  r
  used_credit       rw
```

- vif 번호는 생성 순서대로 1부터 붙고, 모듈이 올라와 있는 동안 재사용되지 않습니다.
- **컨테이너와 vif의 매칭은 번호가 아니라 `ifname`으로 합니다.** kubelet은 containerd가 돌려주는 CNI 결과에서 Pod의 호스트 쪽 veth 이름을 찾고, 같은 `ifname`을 가진 vif에 씁니다.

설정값 (`pace_driver.c` 맨 위의 `#define`, 바꾸면 다시 빌드):

| 이름 | 값 | 의미 |
|---|---|---|
| `MAX_CREDIT` | 10125000 | 주기당 credit (bytes). 810 Mbit/s × 100 ms |
| `PERIOD_MS` | 100 | credit 재분배 주기 |
| `SPLIT` | 5 | 한 주기 credit을 `PERIOD_MS / SPLIT`(20 ms)마다 나눠 지급 |
| `CNI_BRIDGE` | cni0 | vif를 만들 컨테이너 브리지 이름 |

모듈 파라미터 `busy_reclaim`(기본 0): 0이면 min/max가 설정된 vif가 지난 주기에 남긴 credit이 자기 몫의 절반 미만일 때 그 credit을 다음 주기로 넘기지 않고 버립니다.

credit이 부족한 패킷은 vif별 큐(최대 `MAX_CREDIT` bytes)에 넣었다가 credit이 지급될 때 다시 보냅니다.

10주기(1초)마다 dmesg에 `KNU: vif_id:.., weight:.., min:.., max:.., credit:.., extra:.., used:..`를 출력합니다.
`credit`은 weight·min·max로 정한 한 주기 몫, `extra`는 그 주기에 실제로 받은 양과의 차이(idle vif에서 넘겨받으면 +, 넘겨주면 -), `used`는 최근 1초 동안 쓴 양입니다.

## 원본 커널 대비 수정 파일

첫 번째 커밋은 수정하지 않은 NVIDIA Jetson Linux 커널 소스(5.15.148)이고, 두 번째 커밋이 PACE 수정입니다.
GitHub에서 두 번째 커밋을 열거나 `git diff HEAD~1 HEAD`로 원본과의 차이만 볼 수 있습니다.

| 파일 | 변경 |
|---|---|
| `net/bridge/br_private.h` | `net_bridge_port` 끝에 `vif` 포인터 추가, `br_pace_ops`와 `br_pace_pay()` 선언 |
| `net/bridge/br_input.c` | `br_handle_frame_finish()`에서 `br_pace_pay()` 호출 (credit 부족 시 PACE Driver 큐로 넘김) |
| `net/bridge/br_if.c` | `br_add_if()`/`del_nbp()`에서 포트 추가/삭제 훅 호출 |
| `net/bridge/br_pace.c` | 새 파일. PACE Driver 등록/해제(`br_pace_register`/`br_pace_unregister`) |
| `net/bridge/Makefile` | `br_pace.o` 추가, 헤더 패키지로 out-of-tree 빌드를 위한 include 경로 |
| `net/bridge/pace/` | 새 디렉터리. PACE Driver(`pace.ko`) 소스와 Makefile |

## 이전 rpi 구성(vif.c)과의 대응

| 이전 (rpi) | 지금 (Orin) |
|---|---|
| `~/lkm/vif.c` → `vif.ko` | `net/bridge/pace/pace_driver.c` → `pace.ko` |
| `credit_accounting()` (200 ms 타이머) | `credit_accounting()` (100 ms 타이머) |
| `pay_credit()`, `new_vif()`, `del_vif()`, `vif_read()`, `vif_write()` | 같은 이름 |
| `struct ancs_container` | `struct pace_vif` |
| `fp_pay`, `fp_newvif`, `fp_delvif` 함수 포인터, `off_list` | `br_pace_register()`로 등록하는 `br_pace_ops` |
| `MAX_CREDIT` (common.h) | `MAX_CREDIT` (`pace_driver.c`) |

- credit 분배는 논문 Algorithm 1을 따릅니다: 매 주기 weight 비율로 나눈 몫을 더하고(Step 1), 지난 주기에 남긴 credit이 자기 몫 이상인 vif는 idle로 보고 그 주기 몫을 아직 방문하지 않은 vif들에게 넘기며(Step 2), min 보장(Step 3)과 max 제한(Step 4)을 적용합니다.
- vif가 하나뿐이면 제한하지 않습니다.
- 이전처럼 커널(bridge.ko)은 한 번만 바꾸고, `pace.ko`를 `insmod`/`rmmod`로 올렸다 내렸다 하며 실험합니다.
- vif.c 대비 고친 점
  - `/proc` read에서 4바이트 버퍼에 `sprintf`하던 오버플로와 `fileread` 토글 문제를 고쳤습니다.
  - vif 리스트와 credit 값은 spinlock으로, vif 해제는 RCU(`kfree_rcu`)로 보호합니다. rmmod 때 훅을 해제하고 남은 `kfree_rcu`가 끝날 때까지 기다립니다.
  - 패킷마다 찍히던 printk를 없앴습니다. 상태 출력은 10주기마다 합니다.
  - `pace_vif` 구조체는 `pace.ko` 안에만 있어서, 구조체를 바꿔도 bridge.ko를 다시 빌드할 필요가 없습니다.

## 빌드 및 설치 (Jetson에서)

커널 헤더가 필요합니다: `ls /lib/modules/$(uname -r)/build`

NVIDIA 원래 커널로 부팅한 상태여야 합니다. `cat /proc/version`에 `buildbrain@`이 보여야 하고, `nvidia-l4t-kernel`과 `nvidia-l4t-kernel-headers` 패키지 버전이 같아야 합니다.
직접 빌드한 다른 커널(예: `/boot/extlinux/extlinux.conf`의 `DEFAULT`가 다른 항목)로 부팅하면 bridge.ko가 `disagrees about version of symbol __traceiter_br_fdb_update` 오류로 올라가지 않습니다.

`net/bridge/Makefile`에는 `ccflags-y += -I$(src)/../../include/trace/events`가 들어 있습니다.
헤더 패키지에는 `net/bridge/` 소스가 없어서, `include/trace/events/bridge.h`가 include하는 `br_private.h`를 이 저장소의 파일에서 찾도록 하기 위한 것입니다.
따라서 이 저장소는 커널 소스 전체(`include/` 포함)를 받아 둔 상태여야 합니다.

### 1. bridge.ko 다시 빌드 및 교체

```bash
cd ~/qCon--orin-v5.15-
make -C /lib/modules/$(uname -r)/build M=$PWD/net/bridge modules
```

```bash
modinfo -n bridge          # 설치된 bridge.ko 위치 확인
modinfo -n br_netfilter
```

```bash
KDIR=/lib/modules/$(uname -r)/kernel/net/bridge
sudo cp $KDIR/bridge.ko $KDIR/bridge.ko.orig
sudo cp $KDIR/br_netfilter.ko $KDIR/br_netfilter.ko.orig
sudo cp net/bridge/bridge.ko net/bridge/br_netfilter.ko $KDIR/
sudo depmod -a
sudo reboot
```

재부팅 후 확인:

```bash
grep br_pace_register /proc/kallsyms
```

### 2. pace.ko 빌드 및 로드

```bash
make -C net/bridge/pace
sudo insmod net/bridge/pace/pace.ko
dmesg | grep pace
ls /proc/oslab        # Pod를 올리기 전에는 비어 있어야 정상
```

내릴 때:

```bash
sudo rmmod pace
```

### 3. kubelet 교체

[kuber-orin](https://github.com/hyunjinis/kuber-orin)에서 kubelet을 빌드해 교체합니다. 방법은 그 저장소의 `PACE.md`에 있습니다.

### 4. Priority Mapper 실행

인자는 `image_size=요구 속도(Mbps)`입니다. 예 (config1):

```bash
sudo python3 tools/pace/priority_mapper.py <c1 image_size>=300 <c2 image_size>=200 <c3 image_size>=100
```

- weight: 인자로 준 image_size의 크기 순위 (가장 큰 이미지가 가장 높음)
- min: 요구 속도를 링크 용량(`MAX_CREDIT`) 대비 1/1000 단위로 바꾼 값. 요구 속도의 합이 링크 용량을 넘는 경우는 아래처럼 스케줄러가 막으므로 비례해서 줄이지 않습니다.
- 0.1초마다 vif의 rx_bytes가 `ACTIVE_BYTES` 이상 늘었을 때만 min을 적용하고, max는 1000에서 다른 전송 중인 vif의 min 합을 뺀 값입니다.

### 5. 요구 속도의 합이 링크 용량을 넘으면 Pending (pending 브랜치)

main 브랜치는 요구 속도의 합이 링크 용량을 넘으면 min을 비례해서 줄여 모두 실행합니다.
이 브랜치는 Kubernetes extended resource로 노드의 대역폭을 등록해, 남은 대역폭보다 큰 요구 속도를 가진 Pod를 스케줄러가 Pending으로 둡니다.
커널(bridge.ko, pace.ko)과 kubelet은 main과 같고, 다른 점은 Priority Mapper의 비례 축소를 없앤 것뿐입니다.

워커 노드에 대역폭(Mbps, `MAX_CREDIT`과 같은 810)을 등록합니다.

```bash
kubectl patch node <worker> --subresource=status --type=json -p '[{"op":"add","path":"/status/capacity/oslab.knu~1bandwidth","value":"810"}]'
kubectl get node <worker> -o jsonpath='{.status.allocatable}'
```

Pod마다 Priority Mapper에 준 것과 같은 요구 속도를 적습니다. extended resource는 requests와 limits가 같아야 합니다.

```yaml
apiVersion: v1
kind: Pod
metadata:
  name: c1
spec:
  containers:
  - name: c1
    image: <c1 image>
    resources:
      requests:
        oslab.knu/bandwidth: "600"
      limits:
        oslab.knu/bandwidth: "600"
```

config2(600/300/200)를 c1, c2, c3 순서로 만들면 c1(600)과 c3(200)은 실행되고, c2(300)는 600 + 300 > 810이라 `Insufficient oslab.knu/bandwidth`로 Pending이 됩니다.
c1이 삭제되면 c2가 스케줄링됩니다. 확인:

```bash
kubectl get pods
kubectl describe pod c2 | grep -A3 Events
```

이 자원을 등록한 노드에만 이 Pod들이 올라가므로 따로 nodeSelector를 줄 필요는 없습니다.
등록을 지울 때:

```bash
kubectl patch node <worker> --subresource=status --type=json -p '[{"op":"remove","path":"/status/capacity/oslab.knu~1bandwidth"}]'
```

## image_size 동작 확인

```bash
kubectl run c3 --image=busybox:latest --restart=Never -- sleep 3600
```

```bash
journalctl -u kubelet | grep "PACE:"
```

```bash
ip -o link show master cni0
for d in /proc/oslab/vif*; do echo "$d $(cat $d/ifname) $(cat $d/image_size)"; done
```

```bash
sudo crictl inspecti busybox:latest | grep '"size"'
```

확인할 점:

1. kubelet 로그에 `PACE: wrote image size ... vif=/proc/oslab/vifN`가 찍힙니다.
2. 그 vif의 `ifname`이 해당 Pod의 veth와 같습니다.
3. `image_size`가 `crictl inspecti`의 `size`와 같습니다.

`size`는 containerd가 보고하는 값으로, 보통 압축된 레이어 크기의 합입니다.

kubelet 로그에 `no CNI result for sandbox`가 찍히면, 사용 중인 containerd가 verbose PodSandboxStatus에 CNI 결과를 넣지 않는다는 뜻입니다. 다음 명령으로 `cniResult` 항목이 있는지 확인해 주세요.

```bash
sudo crictl inspectp <pod-id> | grep -A20 cniResult
```

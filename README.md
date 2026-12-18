# babeld OWD 补丁

基于 Debian `babeld 1.13.1+ds-1`，将链路度量改为单向丢包与单程延迟（OWD）：

- `patches/01-forward-owd.patch`：使用正向单向代价与 `CLOCK_REALTIME` 单程延迟。
- `patches/02-loss-ewma.patch`：使用 Q24 两级 EWMA 平滑组播 Hello 丢包率、非线性丢包惩罚，并新增 `loss-decay` 与 `loss-penalty` 接口配置项。
- `patches/03-route-hysteresis.patch`：在选路切换时增加平滑代价迟滞门槛（全局 `route-hysteresis` 配置项）。
- `patches/04-kernel-metric-hysteresis.patch`：在启用 `reflect-kernel-metric` 时为内核路由优先级更新增加迟滞死区（全局 `kernel-metric-hysteresis` 配置项），避免微小度量抖动触发频繁的内核路由删加与上层 IGP/BGP 重算。

## 构建

通过 Docker 在 Debian 13 容器中拉取源码、应用 `patches/*.patch`、运行 `tests/metrics.c` 回归测试并打包到 `dist/`：

```bash
# 默认构建 amd64
bash build.sh

# 构建 arm64（需主机配置 QEMU/binfmt）
bash build.sh arm64
```

生成包版本为 `1.13.1+ds-1+owd3`。

## 配置要求

开启 `enable-timestamps` 的节点需同步系统时钟（如 NTP/PTP），且不可与原版 `babeld` 在同一启用时间戳的链路上混部。有线或隧道接口需开启 `link-quality` 以按 Hello 丢包计算代价：

```text
route-hysteresis 8
default type tunnel enable-timestamps true link-quality true rxcost 1 max-rtt-penalty 300 rtt-min 1 rtt-max 300 rtt-decay 16 loss-decay 8 loss-penalty 2048
```

`loss-decay`（默认 `8`，范围 `1..256`）和 `loss-penalty`（默认 `2048`，范围 `1..65535`）均可在 `default` 或单个 `interface` 段配置；`route-hysteresis`（默认 `8`，范围 `0..65535`）与 `kernel-metric-hysteresis`（默认 `8`，范围 `0..65535`）均为全局配置项。省略时使用上述默认值。

## 度量计算

### 1. 链路总代价

节点 A 选择下一跳 B 时，以 B 在 IHU 中通告的 A→B 接收代价（`txcost`）加上 A→B 单程延迟代价（`rttcost`）作为链路代价；本机对 B 的接收代价（`rxcost`）仅用于判定邻居可达性：

```text
cost = min(txcost + rttcost, 65535)
```

接口未启用，或 `txcost`、`rxcost` 任一为 `INFINITY`（65535）时，`cost = INFINITY`。

### 2. 单程延迟（OWD）

- Hello 的 `SUBTLV_TIMESTAMP`（4 字节）携带发送端 `CLOCK_REALTIME` 微秒时间戳（模 $2^{32}$）。
- 邻居收到 Hello 后记录到达时的 `CLOCK_REALTIME` 微秒时间戳，并在下一次发送 IHU 时通过 `SUBTLV_TIMESTAMP`（8 字节）回显一次，无需在同包额外附带 Hello。
- 发送端收到 IHU 后计算单程延迟 `owd = int32_t(receive_us - send_us)`：
  - 丢弃 `< -10 ms` 或 `>= 10 s` 的失步样本；
  - `[-10 ms, 0)` 范围内的微小负偏移截断为 `0`；
  - 有效样本按 `rtt-decay / 256` 进行 EWMA 平滑，并通过 `rtt-min`、`rtt-max`、`max-rtt-penalty` 线性映射为 `rttcost`。

### 3. 丢包 EWMA 与非线性惩罚

开启 `link-quality` 时，根据组播 Hello 的接收（`0`）与缺失（`1`）维护 Q24 定点两级 EWMA 丢包率 `p1`、`p2`：

- 首次收到 Hello（或 16 位可达性窗口归零、序号回退重置后）初始化 `p1 = p2 = 0`。
- 每次收到或缺失 Hello 按 `α = loss-decay / 256`（默认 `8 / 256`）依次更新两级平滑，与 `rtt-decay` 独立：

```text
p1 = p1 + α * (loss - p1)
p2 = p2 + α * (p1 - p2)
```

- 接收代价将丢包权重与接口基础代价 `cost` 解耦，5% 以下使用二次惩罚以钝化偶发随机丢包，5% 及以上保持 `loss-penalty * p / (1 - p)`（默认 `loss-penalty = 2048`）：

```text
rxcost = min(cost + floor(loss_penalty * (p2 / (1 - p2)) * min(p2 / 0.05, 1)), 65535)
```

超过 40 秒未收到 Hello 的老化惩罚及 180 秒不可达门限保持不变。

### 4. 选路迟滞

在保留原版平滑选路（`smoothing-half-life`）的基础上，仅当候选可达路由同时满足实时代价不高于当前路由，且平滑代价比当前路由低超过 `route-hysteresis`（默认 `8`）时才执行切换；当前路由变为不可达（`INFINITY`）时仍立即故障转移。

### 5. 内核度量迟滞

启用 `reflect-kernel-metric` 时，每条已安装路由记录实际写入内核的优先级 `installed_metric`。仅当新优先级与 `installed_metric` 的差值绝对值超过 `kernel-metric-hysteresis`（默认 `8`）时才更新内核路由，更新后死区自动以新优先级为中心重新居中；路由撤回（`INFINITY`）与恢复始终立即同步到内核，卸载或切换路由时按实际 `installed_metric` 精准清理。设为 `0` 时恢复原版逐点更新行为。

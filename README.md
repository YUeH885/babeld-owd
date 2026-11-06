# babeld OWD 补丁

基于 Debian `babeld 1.13.1+ds-1`，将链路度量改为单向丢包与单程延迟（OWD）：

- `patches/01-forward-owd.patch`：使用正向单向代价与 `CLOCK_REALTIME` 单程延迟。
- `patches/02-loss-ewma.patch`：将丢包惩罚权重与基础代价解耦，并对组播 Hello 接收率做 EWMA 平滑。

## 构建

通过 Docker 在 Debian 13 容器中拉取源码、应用 `patches/*.patch`、运行 `tests/metrics.c` 回归测试并打包到 `dist/`：

```bash
# 默认构建 amd64
bash build.sh

# 构建 arm64（需主机配置 QEMU/binfmt）
bash build.sh arm64
```

生成包版本为 `1.13.1+ds-1+owd1`。

## 配置要求

开启 `enable-timestamps` 的节点需同步系统时钟（如 NTP/PTP），且不可与原版 `babeld` 在同一启用时间戳的链路上混部。有线或隧道接口需开启 `link-quality` 以按 Hello 丢包计算代价：

```text
default type tunnel enable-timestamps true link-quality true rxcost 1 max-rtt-penalty 300 rtt-min 1 rtt-max 300 rtt-decay 16
```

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

### 3. 丢包 EWMA

开启 `link-quality` 时，根据组播 Hello 的接收与缺失情况维护平滑接收率 `rate`（满值 `32768`）：

- 首次收到 Hello（或 16 位可达性窗口归零、序号回退重置后）初始化 `rate = 32768`。
- 每次收到 Hello 向 `32768` 平滑，每次缺失 Hello 向 `0` 平滑，衰减系数均为 `rtt-decay / 256`。
- 接收代价将丢包权重固定为 `256`，与接口基础代价 `cost` 解耦：

```text
rxcost = min(cost + floor(256 * (32768 - rate) / rate), 65535)
```

超过 40 秒未收到 Hello 的老化惩罚及 180 秒不可达门限保持不变。

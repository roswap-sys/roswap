<h1 align="center">RoSwap</h1>
<p align="center"><strong>Turn spare RAM on other machines into Linux swap.</strong></p>
<p align="center">
  <a href="#how-it-works">How it works</a> ·
  <a href="#quick-start">Quick start</a> ·
  <a href="#replication-and-recovery">Replication &amp; recovery</a> ·
  <a href="#operations">Operations</a> ·
  <a href="bench/results/2026-12-01-master.md">Benchmarks</a>
</p>

RoSwap exposes remote memory as **`/dev/roswap0`**. Linux decides which pages to swap,
and applications keep using their usual allocators. No kernel patch, SDK, or application changes.

- **One-sided RDMA.** The kernel reads and writes registered memory directly. The provider daemon handles setup, not individual page requests. TCP works on ordinary Ethernet.
- **A second chance for slow reads.** With two replicas, a single-page read still pending after **1.5 ms** can race the other copy. The first successful read wins.
- **Recovery while reads continue.** A surviving replica serves pages while RoSwap rebuilds missing copies on another node. You can cap or pause rebuild traffic.
- **Capacity on demand.** The kernel assigns remote memory in **1 MiB** extents on first write. Providers can contribute more chunks as the pool fills.
- **Reclaim after `fork()`.** For workloads such as snapshot scans, the controller can ask Linux to reclaim private anonymous pages from a process's children without targeting the parent.

> **Soft-RoCE benchmark** · 4 KiB random reads at queue depth 1: **23.2 µs p50** and **101.2 µs p99**.
> [Measured on Linux 5.15 with two CPUs, one copy and a 50 ms heartbeat](bench/results/2026-12-01-master.md).
> These are block-device latencies, not application page-fault times or hardware RoCE results.

## How it works

```mermaid
flowchart LR
    subgraph Compute
        VM[Linux swap] --> K["/dev/roswap0"]
        C[Controller] -.->|Generic Netlink| K
    end
    subgraph Provider
        P[Provider daemon] -->|registers| M[Remote RAM]
    end
    P -.->|gRPC registration| C
    K <-->|RDMA READ / WRITE| M
```

The **controller** runs beside the kernel module and installs the provider's memory regions
in the local kernel. On the default **RDMA** path, reclaim issues an RDMA WRITE and a page
fault issues an RDMA READ. Neither operation goes through the controller.
With **TCP**, the kernel sends page requests to the provider daemon instead.

## Quick start

This example creates **512 MiB of single-copy swap over TCP** on two Linux hosts.
Replace `10.0.0.1` (compute) and `10.0.0.2` (provider) with your own addresses.
Use an isolated test network: the example has no authentication or encryption.

### 1. Build on Linux

Install a current stable Rust toolchain with Cargo. On Debian or Ubuntu, run the following
from the repository root on both hosts. The build links RDMA libraries even in TCP mode.

```sh
sudo apt install build-essential linux-headers-$(uname -r) \
    libibverbs-dev librdmacm-dev protobuf-compiler
cargo build --release --bins
```

On the **compute host only**, build and load the module:

```sh
make -C kernel
sudo modprobe rdma_cm
sudo insmod kernel/roswap.ko transport=tcp capacity_mb=512
```

The [kernel build matrix](.github/workflows/kernel.yml) covers Linux 5.10, 5.15, 6.1,
6.6, 6.12, 6.18 and stable. The [Makefile](kernel/Makefile) detects MLNX_OFED headers.

### 2. Start the controller on the compute host

Save as `controller.toml`:

```toml
role = "controller"

[controller]
listen_addr = "10.0.0.1:12221"
```

```sh
sudo ./target/release/roswapd controller.toml
```

### 3. Lend memory from the provider

Make sure `/dev/shm` has at least 512 MiB free. Save as `provider.toml`:

```toml
role = "provider"

[provider]
transport = "tcp"
listen_addr = "10.0.0.2:18515"
controller_addr = "10.0.0.1:12221"
node_id = 1
mem_dir = "/dev/shm/roswap"
chunk_size_mb = 512
num_chunks = 1
```

```sh
sudo ./target/release/roswapd provider.toml
```

### 4. Verify and enable swap

Leave both daemons running. In a second terminal on the **compute host**, check registration and connectivity:

```sh
./target/release/roswapctl cluster 10.0.0.1:12221
sudo ./target/release/roswapctl status
```

Wait for `synced true` in `cluster` and `links_up` greater than zero in `status`.
Run `mkswap` **only on a fresh device**. `swapon --show` should then list `/dev/roswap0`.

```sh
sudo mkswap /dev/roswap0
sudo swapon /dev/roswap0
swapon --show
```

To stop, run `sudo swapoff /dev/roswap0` **before** stopping either daemon or unloading
the module with `sudo rmmod roswap`. If `swapoff` fails, keep the stack running and free local memory first.

<details>
<summary><strong>Use RoCEv2 or Soft-RoCE instead of TCP</strong></summary>

Before starting, omit `transport=tcp` from `insmod` and `transport = "tcp"` from
`provider.toml`. Both ends default to RDMA. Use a provider `listen_addr` on the RDMA
interface. An empty `device_name` enables automatic selection.

For a single pre-registered RDMA region, you can also load the module without a controller.
Set `RADDR` and `RKEY` to the region's address and remote key first:

```sh
sudo insmod kernel/roswap.ko server=10.0.0.2:18515 \
    raddr="$RADDR" rkey="$RKEY" chunk_size_mb=512
```

</details>

## Replication and recovery

The module defaults to `protection=single`. For two copies, add `protection=replica2`
at module load and start two providers with distinct `node_id` values and addresses.
For 512 MiB of fully replicated swap, provide 512 MiB on each host.

- **Writes:** RoSwap waits for the submitted writes to finish. One successful copy is enough for the write to succeed. Pages with only one copy count as `degraded`.
- **Slow reads:** `read_hedge_us` sets the delay before trying the second copy (default `1500`). `hedge_sent` and `hedge_won` show how often the extra read ran and won.
- **Node failure:** To restore two copies after losing a provider, make sure another eligible node has spare capacity. `rebuild_mbps` limits background copying in MiB/s (`1024` by default, `0` to pause). Watch `degraded`, `rebuilt`, `lost` and `rebuild_eta` in `roswapctl status`.

**A daemon restart is different from a host reboot.** During the same boot, a provider
can reopen its chunk files and publish new keys. A new `boot_id` invalidates the old
copies, and `/dev/shm` does not survive a reboot. A checkpoint saves the slot map,
not the page contents.

See the [end-to-end scenarios](tests/e2e/scenarios.py) for link drops, provider restarts,
replica rebuilds, pool exhaustion and checkpoint restore.

## Operations

`sudo sh scripts/install.sh` installs the module, binaries, systemd units and example
configuration under `/etc/roswap/`. Review [module.conf](dist/module.conf),
[controller.toml](dist/controller.toml.example) and [provider.toml](dist/provider.toml.example)
before enabling services. The packaged module config selects **`replica2`**, unlike the single-copy example above.

<details>
<summary><strong>Checkpoints and startup ordering</strong></summary>

Set `map_path` in `[controller]` before the first `swapon`. The controller checks for
mapping changes about once a second and saves again on clean shutdown. To restore after
a module reload, use the same capacity and protection mode and keep the provider chunks
available. `roswap-swapon.service` waits for `/run/roswap/map.ready` before enabling swap.

</details>

<details>
<summary><strong>Control-plane authentication and TLS</strong></summary>

An empty `token` leaves the control plane open. Set the same token on the controller
and providers, and use `ROSWAP_TOKEN` for `roswapctl`. Configure `tls_cert` and `tls_key`
to serve TLS, and `tls_ca` to require client certificates. The default TLS name is `roswap`.
These settings protect gRPC, not the swap data path.

</details>

<details>
<summary><strong>Capacity, node management and monitoring</strong></summary>

- `roswapctl status` shows local kernel state. `roswapctl cluster --json 10.0.0.1:12221` reports the controller's view. `roswapctl links 10.0.0.2:12220` queries the provider.
- `contribute` and `release` manage provider chunks. **Logical capacity does not reserve RAM.** Writes that need a new extent fail if the pool is full. Discard returns unused extents to the pool.
- `grow` changes logical capacity only when the map is empty and no import is active. Linux keeps the size it saw at `swapon` until swap is reactivated.
- `drain` requires `--force` for a single-copy node. `condemn` marks a node dead even when a majority is suspect. Both can put the last copy at risk.

See the [CLI reference](src/bin/roswapctl.rs) for all commands and arguments.

</details>

<details>
<summary><strong>Optional fork reclaim</strong></summary>

Add this section to `controller.toml`, replacing `my-server` with the parent process
name or a quoted PID. The controller uses `process_madvise` on child processes, which
requires kernel support and permission to advise those processes.

```toml
[controller.fork_reclaim]
target = "my-server"
interval_ms = 100
advice = "pageout"
```

Use `cold` instead of `pageout` to mark pages as less recently used without requesting
immediate reclaim. See [fork_reclaim.rs](src/fork_reclaim.rs) for the range selection logic.

</details>

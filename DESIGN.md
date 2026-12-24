<!--
Copyright (c) 2026 Timothy Palpant

SPDX-License-Identifier: LGPL-3.0-or-later
-->

# Zest design and component guide

Zest is an allocation-conscious C++23 library that complements Zephyr's C APIs
with typed hardware handles, reusable embedded behavior, and application-level
services. It favors explicit initialization, explicit errors, caller-owned
storage, static composition, and `noexcept` APIs.

## Relationship with zpp

[lowlander/zpp](https://github.com/lowlander/zpp) is a similar but distinct
project. It describes itself as an experimental C++20 wrapper around Zephyr's C
API and currently covers primarily kernel and standard-library-adjacent
facilities. It is header-only, declares its API unstable, and its latest commit
was made in January 2023 for the Zephyr 3.1 era.

Zest complements zpp **without depending on it**:

- Zest owns typed peripheral wrappers, signal-processing helpers, control
  primitives, and application services.
- Zest does not attempt to replace the standard library with a broad
  kernel-primitives layer. Its kernel helpers are the fixed-storage building
  blocks the higher layers need, plus the few primitives an application would
  otherwise reach into the C API for.
- Zest uses the C++23 standard library directly where the configured toolchain
  provides it, including `std::expected`, `std::span`, and `std::chrono`.
- Public wrappers expose native Zephyr handles where that materially improves
  interoperability, but zpp is not a build or API dependency.

## Architectural layers

| Layer | Examples | Purpose |
| --- | --- | --- |
| Vocabulary | `Error`, `Result<T>`, `Quantity`, `FunctionRef` | Types every other layer speaks in |
| Hardware handles | `AdcChannel`, `GpioOutput`, `PwmOutput` | Thin, typed Zephyr wrappers |
| Reusable behavior | `MovingAverage`, `PidController`, `RetryPolicy` | Hardware-independent, host-testable |
| Services | `BatteryMonitor`, `WifiManager`, `HttpClient` | Stateful application operations |

Zephyr already supplies hardware abstraction through `device`, `adc_dt_spec`,
`gpio_dt_spec`, and related devicetree-aware structures. Zest does not add an
inheritance hierarchy over them. Thin value-semantic wrappers instead add safe
initialization, typed results, consistent errors, and composable behavior.

## Common API conventions

- Constructors capture configuration and do not perform fallible work.
- Fallible setup is performed by an explicit `init()`, `start()`, or `connect()`.
- Expected operational failures use `Result<T>`; see the error model below.
- Public operations that cannot throw are marked `noexcept`.
- Logical states such as GPIO active/inactive are preferred over raw electrical
  levels.
- Buffers are fixed-size or caller-owned unless dynamic allocation is an explicit
  feature of the abstraction.
- Hardware-independent algorithms are header-only and host-tested.
- Per-sample and per-update paths use integer or `float` arithmetic, never
  `double`.
- Runtime polymorphism and virtual bases are avoided unless a concrete use case
  requires them.
- ISR-facing APIs neither allocate nor invoke arbitrary owning callbacks.

## 1. The error model

`Result<T, E>` is `std::expected<T, E>`, defaults `E` to `Error`, and `Result<>`
spells the void case.
`Error` wraps a negative errno in a trivially copyable type the size of an `int`,
so returning one costs nothing extra.

Construction is `explicit`. An `int` in this library is a value; only code that
has decided an `int` *is* a failure may say so. That closes the gap where an
error could be confused with a count, a length, or a descriptor.

Failures that are not errno values keep their own types rather than being folded
in:

| Type | Domain |
| --- | --- |
| `Error` | Negative errno from a Zephyr C API |
| `DnsError` | `enum dns_resolve_status` |
| `CurveError` | Discharge-curve validation |
| `TransformError` | Degenerate numeric ranges |
| `HttpError` | A request stage plus its `Error` cause |

Keeping DNS separate is not cosmetic: `DNS_EAI_NONAME` is `-2`, which as an errno
reads as `-ENOENT`, and `DNS_EAI_MEMORY` is `-12`, which reads as `-ENOMEM`. As a
bare `int` the two domains are indistinguishable.

`check()`, `check_value()` and `check_positive()` translate the
`rc < 0 ? error : value` shape that nearly every Zephyr call has. `ZEST_TRY`
propagates failures when the successful value is discarded; C++23 has no
standard value-binding propagation operator. `Error::message()` is Kconfig-gated
so a flash-tight image can drop the table.

## 2. Units

`Quantity<Rep, Tag, Ratio>` follows the pattern `std::chrono::duration` proves
works: a representation, a tag saying *what* is measured, and a `std::ratio`
saying at what scale. Conversions that cannot lose information are implicit; the
rest need `quantity_cast`. Different tags never interconvert, so millivolts
cannot be passed where ohms are wanted.

The representation is the caller's choice, so nothing here forces floating point
onto a part without an FPU.

## 3. Callables

`FunctionRef<Sig>` is a two-pointer non-owning reference for callbacks scoped to
a call. `InplaceFunction<Sig, N>` owns a callable in fixed inline storage.

Both exist because `void (*)(void *)` plus a context argument does not accept a
lambda that captures, leaving static trampolines and hand-cast context pointers as
the only option. `WorkItem`, `DelayableWorkItem`, `StaticThread`, `MqttClient`,
`WifiManager` and `BluetoothManager` all take capturing lambdas, and none of them
allocate.

A callable too large for the configured storage is a compile error naming the
size required, never a silent allocation.

## 4. Arithmetic and the FPU

No common Cortex-M part — M0, M0+, M3, M4F or M33 — has a double-precision FPU.
`double` in a per-sample path is therefore a soft-float library call costing
hundreds of cycles and several hundred bytes of `__aeabi_d*` in the image.

Zest defaults to `float` where floating point is natural and provides an integer
alternative wherever one is exact:

| Floating point | Integer alternative |
| --- | --- |
| `ExponentialMovingAverage<T, float>` | `ShiftMovingAverage<T, Shift>` |
| `Calibration<T, float>` | `IntegerCalibration<T>` |
| `LinearMap<T, float>` | `integer_map<T>()` |
| `SlewRateLimiter<float>` | `slew_toward<T>()` |
| `PwmOutput::set_duty_cycle(float)` | `PwmOutput::set_duty(PerMille)` |

`ExponentialBackoff` uses an integer percentage growth factor, and `RgbLed`,
`Servo` and `Buzzer` scale in per-mille.

## 5. ADC channels

```cpp
zest::AdcChannel channel{ADC_DT_SPEC_GET(DT_ALIAS(sensor))};

ZEST_TRY(channel.init());
auto raw = channel.read_raw();
if (!raw) return zest::fail(raw.error());
auto microvolts = channel.read_average_microvolts(16);
if (!microvolts) return zest::fail(microvolts.error());
const zest::Millivolts millivolts = zest::quantity_cast<zest::Millivolts>(*microvolts);
```

Sample width follows the channel's configured resolution, so an 18- or 24-bit
part is read correctly and an unsigned 16-bit reading above `0x7FFF` does not come
back negative.

Averaging uses `adc_sequence_options::extra_samplings`, entering the driver once
for N samples instead of N times, with a fallback for drivers that decline
multi-sampling.

**One voltage scale to read from, the units to convert.** Every read resolves in
microvolts — the finest scale the converter can resolve — and stops there. A
coarser view of the same value is a `quantity_cast` to `Millivolts` or `Volts`,
which may truncate: a microvolt-to-millivolt conversion is fine → coarse, the
direction that needs an explicit conversion under the `std::chrono` rule. There
is no separate millivolt read method because the units type already provides that
conversion and the reader should not choose a rounding scale for the caller.
Reporting at the finest scale keeps full resolution for small signals: a bridge,
a thermocouple, an instrumentation amplifier's output.

`VoltageDivider` is the reusable adaptor between `AdcChannel` and
`BatteryMonitor`. It stays its own header because reconstructing an input voltage
from a divider is not battery-specific, and it reconstructs at whatever scale it
read, so a divider over a microvolt read returns microvolts.

```text
AdcChannel -> VoltageDivider -> BatteryMonitor::percent(BatteryCurve)
```

`zest/battery.hpp` holds both halves of the battery layer, but they remain
separate types because they fail differently. A discharge curve is a constant of
the design, validated once, and carries its voltages as `Millivolts`; reading the
cell is I/O that fails per call. Fusing them would force every charge estimate to
handle three `CurveError` cases a valid literal can never produce. `BatteryMonitor`
composes the two: it owns the divider and the averaging policy and reads the cell
in microvolts; the curve is passed to `percent()`, which converts the reading
down to the curve's millivolt scale and interpolates.

`battery_curve()` is `consteval`, so a malformed literal curve fails the build
rather than becoming a runtime error nobody handles. `percent_at()` cannot fail.

The curve half depends on nothing — not even Zephyr — so it is exercised by the
host test suite and costs a curve-only image no driver headers. `BatteryMonitor`
is therefore declared under `CONFIG_ZEST_BATTERY_MONITOR`, which is exactly when
the ADC dependencies it pulls in are guaranteed present.

## 6. GPIO

`GpioOutput` tracks the last state it drove, so `state()` is exact and
infallible. It does not read the pin back: Zephyr documents `gpio_pin_get_dt()`
for *input* pins, and a pin configured `GPIO_OUTPUT_*` has its input buffer
disabled on most SoCs, so the read returns a driver constant dressed up as a
`GpioState`.

`read_pin()` covers the cases where the electrical level genuinely matters, and
refuses unless `init(state, /* enable_readback = */ true)` configured for it.

Because the object carries state, `set()` and `toggle()` are non-const.

## 7. Buttons

`Button` adds application behavior without invoking application code from an ISR:
`enable_interrupts()` translates both-edge activity into a semaphore, and `poll()`
and `wait()` perform debouncing and event decoding in thread context. Events are
`pressed`, `released`, `clicked` and `long_pressed`.

## 8. Sensors

Sensor access targets Zephyr's Read-and-Decode API rather than building a large
abstraction over the older `sensor_sample_fetch()` and `sensor_channel_get()`
pair:

- `SensorReader` — one blocking read of one sensor or channel.
- `SensorBatch` — several channels in one operation.
- `AsyncSensorReader` — RTIO mempool-backed acquisition.
- `SensorChannel<Data, EncodedBufferSize>` — fixed encoded storage for one typed
  channel.
- `PeriodicSampler<Source>` — owns the scheduling policy rather than the sensor.
  A read error does not advance the deadline, so a failing sensor is retried on
  the next poll rather than at the sampling interval.

RTIO is explicit: concurrent, batched or streaming I/O uses an
application-provided context and mempool.

## 9. Buffers

`SpscRingBuffer<T, N>` is a lock-free ring for exactly one producer and one
consumer. It is what a sampling callback pushes into and a worker drains:
`MessageQueue` is a kernel synchronization primitive that can block, wakes a
waiter per message, and cannot be inspected without removing, which makes it the
wrong tool for buffering a sample stream.

`push_overwrite()` and `clear()` touch both ends, so they require the two sides to
be the same context or externally synchronized. `try_push()`, `try_pop()`,
`peek()` and `drain()` respect the single-producer, single-consumer split.

## 10. Kernel facilities

The kernel surface stays small, covering the three shapes an application would
otherwise reach into the C API for: `DelayableWorkItem` for retry, timeout and
debounce; `WorkQueue<StackSize>` so slow work stays off the system queue; and
`Mutex` with `ScopedLock`, which releases on the early-return paths where a
hand-written unlock gets forgotten.

`detail::timeout()` converts durations through microseconds and rounds up, so a
requested wait is never shorter than asked. Truncating to milliseconds turned
`put(value, 500us)` into a non-blocking call reporting a failure the caller could
not distinguish from a full queue.

`StaticThread` and `WorkQueue` accept a name, which is what makes a fault dump or
the thread analyzer readable.

**Storage duration.** `StaticThread` and `WorkQueue` embed Zephyr stack macros
whose architecture-specific alignment only holds for objects with static storage
duration. Declare them at file or class scope, never on another thread's stack.
A `static_assert` cannot detect this, so it is a contract.

## 11. Watchdog

Zephyr's watchdog API is per-device for setup and per-channel for feeding:
`wdt_install_timeout()` adds a channel, but `wdt_setup()` starts the peripheral
and is rejected once it is running. Modeling a channel as if it owned the device
meant a second channel's `init()` failed with an error that read like a driver
fault.

`WatchdogDevice` installs channels and is started once; `WatchdogChannel` only
knows how to `feed()`. A channel stores the native Zephyr device pointer, whose
lifetime is static, rather than borrowing its `WatchdogDevice` facade. The
facade may therefore be temporary without leaving installed channels dangling.
Feeding before setup is left to the native driver to reject.

`TaskWatchdog` is the one for watching threads: many deadlines over a kernel timer,
with a hardware watchdog behind it at most. Its channels feed with no result and do
nothing when unset, because a thread whose watchdog failed to start has nothing
better to do than carry on.

## 12. Persistence

`Settings` gives typed access to a subtree. Only `TriviallySerializable` values
get an automatic binary codec, and that concept rejects pointers, arrays,
references and view types.

Trivial copyability alone was not enough: `std::string_view` is trivially
copyable, so an unconstrained overload wrote a *pointer and a length* to flash for
`set(key, std::string_view{ssid})` — a call that looks exactly like the intended
one and reads back as a dangling view after reboot. Explicit `std::string_view`
overloads now persist the characters.

`set()` and `get()` use `settings_save_one`/`settings_load_one`, which bypass the
handler mechanism; `load()` calls `settings_load_subtree` so values owned by other
subsystems become visible.

`NetworkSettingsStore` holds the Wi-Fi network and MQTT broker of a device whose
credentials are typed into a shell. Its record is a stored format, pinned by a
`static_assert` and a test: devices in the field hold it.

`ProvisionedWifi` carries an explicit version, so a future layout change is
detected rather than misread. The pre-shared key is stored in plaintext, because
Zephyr's settings backends do not encrypt.

`RetainedValue` writes payload, then checksum, then magic word, so a reset partway
through leaves the record invalid rather than plausible. A release fence enforces
that order — without one the compiler may sink the magic store ahead of the
payload it guards, defeating the scheme.

## 13. Networking

`Poller<N>` wraps `zsock_poll`, so one blocking call covers every socket an event
loop owns.

`MqttClient` exposes what a loop actually needs — `poll_fd()` and
`keepalive_time_left()` — rather than leaving them to be dug out of the transport
union. `publish()` draws message ids from a monotonic counter; defaulting every
message to `1` made QoS 1 and 2 acknowledgements uncorrelatable.

Zephyr's client leaves three things to its caller that are easy to miss, and
`MqttClient` does them. `mqtt_disconnect()` refuses before CONNACK and leaves the
socket open, so `disconnect()` closes it regardless. A payload stays in the socket
until it is read, and blocks everything behind it, so `read_payload()` always
consumes all of it. Unanswered pings are counted but never acted on, so `service()`
ends a connection whose last ping went unanswered for a whole interval.

`MqttSession` is a step function rather than a thread. The loop around it always
has something else to look after --- the Wi-Fi link, a watchdog, an update check
--- and a thread of its own would only move that into cross-thread signalling. Its
backoff starts over only after a connection that lasted, so a broker that accepts
and then drops the client is not hammered.

`WifiManager` covers `open`, WPA2-PSK, PSK-SHA256, WPA3-SAE and enterprise
security, plus band and BSSID pinning, `scan()` for provisioning UIs, and
state-change callbacks so applications can react rather than poll.
`disconnect()` waits for the driver, because until it lets go the interface still
has the old network's address, which would pass for a new connection. `signal()`
asks the driver for RSSI and channel; `connect()` does not, since the ESP32 driver
has been seen to block that request right after DHCP binds.
`ConnectionInfo` is sized for IPv6 and exposes `string_view` accessors.

`HttpClient` can keep a connection open for a following request to the same
origin. A device posting telemetry on a timer otherwise pays a fresh TCP and TLS
handshake every time, which on a battery is the dominant energy cost of reporting.
Its stack cost is documented and Kconfig-tunable, and TLS is a separate option so
a plain-HTTP device does not pull in mbedTLS.

`StaticCredential` registers a credential that already lives in read-only memory.
`tls_credential_add()` retains the caller's pointer rather than copying, so
copying into RAM first spends the credential's size for no benefit — on a small
part, a meaningful fraction of the budget. `OwnedCredential<N>` copies, for a
credential that arrives at run time.

## 14. Bluetooth

Bluetooth does not compress the way Wi-Fi does. `WifiManager` is thin because a
station has one operation shape — associate, take a lease, carry IP — and a
clean seam above it: everything after association talks sockets and never names
the manager again. Bluetooth has no such seam, because the connection is not the
product. Getting to `connected` is a small fraction of the work, and the value
is entirely in the profile above it — GATT, A2DP, BAP — each with its own
registration order, its own callback structs and its own negotiated parameters.
Zephyr's API is already that abstraction; a C++ class in front of it would have
to be one class per profile, and would take the global connection callbacks away
from the profile code that needs them.

So this splits in two.

`zest/ble.hpp` is the layer that does generalize: the plumbing every profile has
to get right before it can start. `BleConnection` is an owning `bt_conn`
reference, because reference counting across callbacks is the single easiest
thing to get wrong and a missed `bt_conn_unref()` surfaces much later as an
unexplained `-ENOMEM` from an unrelated connect or advertiser start.
`BleConnectionObserver` narrows the connection callbacks to one role, because
Zephyr broadcasts every callback to every registration and an application
holding two links otherwise sees both links' events in both handlers.
`BleAddress` carries the `char[BT_ADDR_LE_STR_LEN]` that every callback
otherwise declares by hand. None of these owns the stack or assumes a single
connection, so they compose with hand-written profile code.

`BluetoothManager` is the narrow convenience above that, and only covers one
shape: a single-link BLE device that advertises, accepts a connection and
exposes a characteristic. It takes the connection callbacks for itself and holds
one `bt_conn`, so an application with two links, an opposite-role second link,
or a profile of its own wants the primitives instead.

## 15. Driving hardware Zephyr's API only half-covers

Three of Zephyr's driver APIs stop short of what an application that actually
uses the peripheral needs, in the same way and for the same reason: they were
designed around the simple case and the hard case has to reach past them.

`AdcChannel` was the clearest. Zephyr's ADC API is one-shot — `adc_read()`
converts a sequence and stops — so anything wanting a continuous or
hardware-triggered stream drives the converter itself. Such an engine still
needs the channel's device, id, resolution, differential flag, reference and
gain; it just never wants the read. Folding all of that into the class whose
purpose *is* the read left an acquisition engine holding an `AdcChannel` it
never called, or copying the conversion arithmetic. `AdcChannelSpec` is that
half on its own, and `AdcChannel` is now it plus the one-shot path.

I2S is the opposite problem: the API is complete, and two of its contracts are
carried only in prose. `i2s_read()` transfers a memory-slab block to the caller,
and `i2s_write()` takes one — including when it fails. A path that forgets a
`k_mem_slab_free()` starves the queue several blocks later, which presents as
the stream stopping rather than as a leak, and one that frees after a failed
write corrupts the slab. `I2sBlock` makes the receive side a scope;
`I2sOutput::write()` allocates, copies and submits so the transmit side has no
free to get wrong.

`Uart` is the polling API and stays that way — it is right for a sensor that
answers a command every few hundred milliseconds, and it needs no interrupt
configuration or buffer sizing. A link carrying a continuous stream cannot use
it at all, so `BufferedUart` is the interrupt shape, built on `ByteRing`.
`ByteRing` exists because `SpscRingBuffer` is typed on the element: hardware
wants to write *into the buffer's storage* and then say how much it managed,
which is a claim/finish operation, not a `try_push`.

## 16. Firmware updates

`FirmwareUpdate` covers staging an MCUboot image and confirming it, and says
nothing about where the bytes come from. Transport is the application's — an
HTTP range request, an MQTT topic, a serial link — and each has its own
authentication, framing and retry policy; what follows the transport is
identical for all of them.

The step worth naming is the confirmation. Under a swapping bootloader mode a
freshly installed image runs on trial, and unless it confirms itself the
bootloader restores the previous one on the next reset. That is what makes an
unattended device safe to update, and it is lost silently: the update appears to
work, and then a device that rebooted for an unrelated reason comes back on the
old firmware. `confirm_running_image()` belongs where the new build has proved
something end to end, not at the top of `main()`.

`OtaClient` is the other half. `FirmwareUpdate` knows where an image goes and
nothing about where it came from; `OtaClient` fetches from a static directory
(a `manifest.json` and the images it names, behind any web server that honours
HTTP Range) and knows nothing about where the bytes end up. It reads the
manifest and streams a named image, one range request at a time, into a sink the
caller supplies, so an image never has to fit in RAM. Everything that is policy
stays with the application: when to check, whether "different" or "newer" means
install, whether the sink writes the spare slot for a swapping bootloader or the
primary slot in place (a firmware loader run from the secondary slot), and what
follows. A client that owned those choices would fit exactly one product; two
already differ on all of them.

It carries no authentication, deliberately. Over plain HTTP the manifest and the
bytes are untrusted, so the image must be authenticated by a signature the
bootloader checks, and the worst a hostile network can then do is make an update
fail. That is also why no TLS heap is needed. The one thing checked in the
client is that a manifest cannot aim the download elsewhere: the image name must
be a bare file name, resolved against the directory it was given.

Working buffers (the manifest, one chunk) are heap-allocated for the length of a
call. As a member of an object on a thread's stack they overflow it under the
HTTP and TCP call chain, and as statics they cost RAM the whole time --- on a
small ESP32 a few KB of statics moved the DRAM layout enough to break early
flash initialisation. Errors say which step failed (`OtaStage`) and carry the
byte offset, because "the update failed" is not something a device with no
screen can be debugged from.

`OtaUpdater` is that policy for the common case --- install what is strictly newer,
verify the header, arm a trial boot --- written once because every project had the
same copy of it. When to check, when to reboot and when to confirm remain the
application's.

`usb_host_awake` is unrelated to updates but keeps their fallback working: on ESP32
parts with a USB Serial/JTAG port, light sleep takes the port down, and with it
flashing over USB. The decision is a small state machine tested on the host; the
ESP32 source only reads the start-of-frame bit and holds the sleep lock.

## 17. Thread safety

| Category | Contract |
| --- | --- |
| Pure value types (`Error`, `Quantity`, filters, transforms, `PidController`, `StateMachine`) | Not synchronized. One owner, or the caller synchronizes. |
| `SpscRingBuffer` | One producer, one consumer, concurrently. `push_overwrite()` and `clear()` need both sides in one context. |
| `MessageQueue`, `Semaphore`, `Mutex` | Fully thread safe. `try_put`, `try_get` and `give` are ISR-safe. |
| `WorkItem`, `DelayableWorkItem` | `submit()`/`schedule()` are ISR-safe. Replacing a handler must not race a pending run. |
| Hardware handles (`AdcChannel`, `GpioOutput`, `PwmOutput`) | One owner per peripheral. |
| `WifiManager`, `BluetoothManager` | Lifecycle operations are serialized internally. One instance per interface or stack; a second is inert and reports `errors::no_device`. |
| `BleConnection` | Not synchronized, like any other handle. Callbacks run on the Bluetooth RX thread while application code waits on another, so assign and reset a shared one from a single context. |
| `BleConnectionObserver` | Registration and dispatch are serialized. Handlers run on the Bluetooth RX thread and must not block; install them before `start()`. |
| `HttpClient`, `MqttClient`, `MqttSession`, sockets | One owner. Not safe to use from two threads at once. |
| `OtaUpdater` | One owner; `progress()` may be read from any thread. |
| `NetworkSettingsStore`, `TaskWatchdogChannel::feed()` | Thread safe. |
| `Button`, `LedPatternPlayer` | Poll from one context. |
| `I2sBlock`, `FlashPartition`, `FirmwareUpdate::Writer` | Move-only handles with one owner. |
| `ByteRing` | One producer and one consumer, concurrently — an ISR and a thread. A claim and its finish are one operation on one side. |
| `BufferedUart` | The ISR is the producer on receive and the consumer on transmit; application calls are the other side of each. |

## 18. Testing

Two layers, deliberately separated:

- **`tests/host`** builds the Zephyr-independent headers with a plain host
  compiler under `-Werror`. It runs in seconds without a west workspace, which is
  what makes the numeric layers practical to iterate on. Fifteen suites.
- **`tests/smoke`** is a `ztest` application. Every `*.conf` is a separate
  configuration, and CI discovers them by glob, so adding a `.conf` adds it to the
  matrix and the two cannot drift apart.

`native_sim` produces a real executable, so CI runs the suites rather than only
building them.

The network clients run against fake servers on the loopback interface, `WifiManager`
against a fake station driver, and `OtaUpdater` writes a real slot of simulated
flash. Their life cycles --- a peer that closes, stalls or never answers --- are
where the bugs have been, and compiling the headers does not reach them.

`PowerManager` needs a board advertising `HAS_PM`, which `native_sim` does not, so
`power.conf` is built separately on `qemu_cortex_m3` and CI asserts the option
actually took effect. An option that silently resolves to `n` is a test that
passes while covering nothing.

## 19. Buses

`I2cDevice`, `SpiDevice` and `Uart` cover the part that has no Zephyr driver,
which every sensing project eventually has. They follow the library's conventions
--- spans rather than pointer-and-length, `Result` rather than errno, no
allocation --- and expose their native specs for anything they do not cover.

`SpiDevice` offers transfers rather than a register protocol, because the
read/write bit's position varies by part. `Uart` is deliberately the polling API:
no interrupt configuration, no ring buffer sizing, nothing beyond
`CONFIG_SERIAL`. Its reads take a timeout, so they cannot hang a thread the way a
raw `uart_poll_in()` loop does.

## 20. Serialization

`zest/schema.hpp` declares a struct's shape once; `zest/json.hpp` and
`zest/cbor.hpp` are codecs over it, and `zest/serde.hpp` makes the format a
template argument. Declaring the shape twice would guarantee the two descriptions
drift, so there is exactly one.

The field table is Zephyr's `json_obj_descr`. Reusing it rather than inventing a
parallel type is deliberate: it already carries every fact a serializer needs ---
name, offset, width, kind, and sub-tables for nested objects and arrays --- and it
lets the JSON codec hand the table to Zephyr unchanged. The header declares the
struct without requiring `CONFIG_JSON_LIBRARY`, so a CBOR-only image does not drag
in the JSON library.

Deducing the representation from the member type is the point: a hand-written
token against the wrong width decodes incorrectly and silently, and a C macro
cannot check it. The mapping was chosen after confirming Zephyr's
`equivalent_types()` accepts a document `NUMBER` against every numeric descriptor
and treats `TRUE` and `FALSE` as interchangeable for bools.

| C++ member | Representation |
| --- | --- |
| `bool` | boolean |
| `int8/16/32_t`, `uint8/16/32_t` | integer, width from the member |
| `int64_t`, `uint64_t` | 64-bit integer |
| `float`, `double` | floating point |
| `char[N]`, `std::array<char, N>` | text, **copied** |
| `char *`, `const char *` | text, **borrowing** (JSON only on decode) |
| `enum` | its underlying integer type |
| a type with its own schema | nested object |
| array plus a `std::size_t` count | array |

`char[N]` mapping to a copy is a case where the C++ layer offers something the C
API does not: Zephyr implements `JSON_TOK_STRING_BUF` but publishes no macro for
it, so from C the path of least resistance is the borrowing `char *` form, and the
borrowing is easy to miss until the buffer is reused.

### Where the codecs differ, and why

CBOR delegates to zcbor, the library Zephyr already uses for MCUmgr, LwM2M
SenML-CBOR and CoAP. It is the better default where both ends are yours: about
half the bytes, no text parsing, decoding never touches the input buffer, and
nothing depends on NUL termination.

Two asymmetries are deliberate rather than incidental:

- **`char *` decodes under JSON but not CBOR.** JSON's parser can terminate the
  token in place; CBOR text is length-prefixed and not terminated, so a C string
  pointed at it would read past the value into the next item. The CBOR codec
  refuses rather than returning that pointer.
- **Arrays of objects work under JSON but not CBOR.** Zephyr's descriptor records
  an object array's element *descriptor* but not its element *stride*, which
  Zephyr recomputes internally from member alignments. Replicating that arithmetic
  risks striding through the array incorrectly, so the CBOR codec rejects the shape
  with a `static_assert` --- a build error naming the problem, rather than a
  runtime failure or, worse, silently wrong data.

Two implementation constraints are worth recording, because both are invisible
until you try:

- **Zephyr's array macros cannot be used from C++.** `Z_JSON_ELEMENT_DESCR` builds
  its element descriptor with a C99 compound literal, which is not valid C++.
  Element descriptors are named `static constexpr` members of a helper template
  instead, which also places them in read-only memory.
- **Union arms are initialized, never assigned.** `json_obj_descr` holds an
  anonymous union, and activating a member by assigning to a subobject is not
  permitted in a constant expression, so each descriptor is one designated
  initializer chosen with `if constexpr`.

Structural limits are diagnostics rather than silent truncation: offsets exceed
the descriptor's 16-bit field beyond 64 KB, names exceed its 7-bit length beyond
127 characters, and presence is reported in a 64-bit bitmap so a schema is capped
at 64 fields.

`Parsed<T>` carries that bitmap. A field that was absent keeps its
value-initialized contents, indistinguishable from a field that was present and
zero, so `has()` exists for the cases where those differ. Both codecs skip keys
they do not model, so a sender adding fields does not break a receiver.

## Implementation status

Everything described above is implemented. Known gaps, deliberately not yet
covered:

- No flash-backed record store over `stream_flash` or ZMS, so offline logging
  while the network is down remains application code. The codecs cover payload
  encoding; the durable buffer behind them does not exist yet.
- No GATT service or characteristic helper beyond advertising.
- The codecs inherit their libraries' constraints: JSON parsing mutates its
  buffer and borrows into it, every schema field is always encoded, and members
  must be C-compatible. Per-value omission, or parsing into a `std::string_view`,
  would require owning a codec rather than wrapping one.
- The CBOR codec does not support arrays of objects; see above.
- `HttpClient` exposes no response headers and does not follow redirects; Zephyr's
  client offers no user-data slot on its header callback in this version, so the
  `HeaderHandler` overload is accepted for API stability and currently ignored.

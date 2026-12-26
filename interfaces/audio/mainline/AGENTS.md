# Notes for AI agents working on this HAL

> See the repository root `AGENTS.md` (`hardware/mainline/common/AGENTS.md`)
> and `docs/` for shared code style, formatting, workflow, and commit
> conventions. This file only covers what's specific to this directory.

Read `README.md` first for the product view, `INITIAL_IMPLEMENTATION.md` for
the original requirements. This file is about the code.

Before starting work, read `TODO.md`: what works and where it was verified,
known issues, and the list of what is left, in order. Update it in the same
commit when you change any of that.

## Ground rules

* Our own code uses Google naming (`CamelCase()` functions, `snake_case_`
  members, `kConstant`); overrides of AIDL / example HAL methods keep their
  original `camelCase` names.
* Log tags start with `MainlineAudio_`.
* The init services are named `vendor.audio-hal-aidl` and
  `vendor.audio-effect-hal-aidl`, not `...-mainline` as
  the `implementing-generic-hals` skill would have it: `audioserver.rc` only restarts,
  starts and stops the stock names with audioserver, and the HAL must restart
  with it, because it keeps the state of the dead client (see the comment in
  the `.rc`). Do not rename them back.
* Commit subject prefix: `mainline/common: interfaces/audio/mainline: `.
  See the `git-commit-style` skill (+ root `AGENTS.md` for the subject prefix)
  for the rest of the message format.
* Keep `README.md` (properties table, device model) in sync with the code.

## Where things are

```
main.cpp                   Process entry: registers IConfig/default, IModule/default,
                           IModule/r_submix, (build option) IModule/bluetooth and
                           vendor.mainline.audio.IControl/default.
MainlineConfig.*           IConfig: engine config XML from /odm|/vendor|/system etc, else the APEX,
                           default surround config.
ModuleMainline.*           IModule: subclass of the example HAL's Module. Creates
                           streams, fills profiles of connected external devices,
                           owns the DeviceInventory and RoutingController.
                           ITelephony / VoiceSession: the hostless cellular voice
                           PCM, when a voice PCM was discovered.
Properties.*               vendor.audio.mainline.* -> struct Properties.
aidl/                      vendor.mainline.audio: the control interface (IControl)
                           between the HAL and its settings app, and its framework
                           compatibility matrix entry. Version 1 frozen, version 2
                           in progress (freeze it before it ships).
control/
  ControlService.*         IControl: reads the module's state for the settings app,
                           adjusts the mixer.
  MixerSettings.*          Mixer values set through IControl: stored, re-applied at
                           start and after every UCM device enable.
  SettingsStore.*          Properties overrides set through IControl: confirmed
                           set, trial with timeout and start limit, restart.
  OutputSettingsStore.*    Output processing set through IControl: stored, kept in
                           step with the module's dsp::OutputConfigs.
  StateStore.*             Key / value files in /data/vendor/mainline_audio.
dsp/                       Output processing. No AIDL, no ALSA calls.
  OutputConfig.*           Per endpoint config (layout, fill, bass management, swap,
                           mono, levels, delays) and its text form.
  OutputConfigs.*          Thread safe configs by Endpoint::Key() + the test tone;
                           streams poll its version.
  OutputProcessor.*        One per open PCM: format <-> float, channel matrix, LR4
                           crossover, levels, delay lines, pink noise test tone.
  Biquad.h                 Butterworth sections, Linkwitz-Riley 4th order.
settings/                  The settings app (Kotlin) in the APEX, plus routing/ (the
                           product app for default devices) and common/; own
                           AGENTS.md.
alsa/                      Thin C++ wrappers over alsa-lib. No Android types except
                           in AlsaFormat (AIDL <-> ALSA formats/channels/profiles).
  AlsaCard.*               Card / PCM enumeration through snd_ctl.
  AlsaPcm.*                RAII PCM: open (hw: then plughw: fallback, or strict for
                           IEC 61937), read/write with xrun recovery, position,
                           latency, capability probing, PCM identity.
  AlsaMixer.*              "alsactl init"-like mixer initialisation (no-UCM cards, USB).
  AlsaControls.*           Generic snd_ctl access: list / write the user adjustable
                           MIXER controls (control interface's mixer).
  AlsaError.*              RAII handle types, error strings, alsa-lib error handler.
  HdaFrontPanel.*          AC97 front panel workaround: front jack pins of HD Audio
                           codecs without presence detection (sysfs, reconfig).
ucm/                       alsa-lib Use Case Manager.
  UcmManager.*             snd_use_case_mgr_t wrapper: boot sequences, verb, devices
                           with their values, enable/disable with conflict handling.
  UcmDeviceMapper.*        UCM device name -> routing::DeviceRole.
routing/                   Android side model.
  DeviceRole.h             Enum of the roles a path can play (speaker, headphones, ...).
  Endpoint.h               One device port: AIDL device + ALSA path + capabilities.
  DeviceInventory.*        Start-up discovery: cards -> endpoints, role assignment,
                           promotion, null endpoints, USB endpoint synthesis.
  ConfigurationBuilder.*   Endpoints -> Module::Configuration (ports, routes, configs).
  RoutingController.*      Reference counted UCM device enable/disable.
  PcmArbiter.*             Which output stream may open an exclusive PCM device;
                           direct streams pre-empt mixed ones.
stream/
  StreamMainline.*         DriverInterface on top of alsa::Pcm, in/out stream classes.
  NullDevice.*             Paced discard / silence when there is no hardware.
passthrough/               HDMI compressed audio passthrough (IEC 61937).
  Format.*                 EncodedFormat, IEC 61937 transport per format (rate,
                           channels, HBR, channel status), the only AIDL <->
                           encoded format and audio_format_t conversions.
  SinkCapabilities.*       What the sink decodes (from the ELD or a property).
  Eld.*                    ELD bytes -> SinkCapabilities. No ALSA, no AIDL.
  HdmiControl.h            The vendor boundary: ELD, channel status, HBR.
  AlsaHdmiControl.*        HdmiControl on ALSA controls, found by locators.
  Quirks.*                 Per driver: locator order, HBR support.
  Encoder.*                The only user of the packers: the spdif/ fork, and
                           FfmpegEncoder.cpp (DTS-HD, TrueHD) with the
                           ffmpeg_passthrough Soong option.
  PassthroughSink.*        What a passthrough stream writes to: Encoder +
                           HdmiControl + strict alsa::Pcm, content positions.
config/                    XMLs installed into the APEX (effects, policy engine).
spdif/                     Fork of AOSP libaudiospdif (IEC 61937 packer), own
                           Android.bp, upstream formatting. See spdif/README.md.
```

`spdif/` is an imported component (root `README.md`, Upstreams): never run
`clang-format` on it, keep its upstream names and layout, and only change it
for what the HAL needs from the packer (new frame scanners / formats). Record
every local change in `spdif/README.md`. Its public headers have the same
paths as the upstream ones exported by `libaudioutils`, so a module using it
must list `spdif/include` in its own `local_include_dirs`.

The policy engine XMLs are parsed by the example HAL's xsdc-generated parser,
whose schema is frozen and *narrower* than the legacy audio policy engine
parser in `frameworks/av` these files were derived from. An unknown enumerator
becomes `UNKNOWN` and makes the HAL `LOG_ALWAYS_FATAL` at start-up, so validate
after every edit:

```sh
xmllint --noout --xinclude \
    --schema hardware/interfaces/audio/aidl/default/config/audioPolicy/engine/audio_policy_engine_configuration.xsd \
    config/audio_policy_engine_configuration.xml
```

## Reused from the example HAL (`hardware/interfaces/audio/aidl/default`)

We link `libaudioserviceexampleimpl` statically and derive from:

* `Module` (port / patch / stream bookkeeping, connectExternalDevice logic,
  debug simulation). Extension points we override: `createInputStream`,
  `createOutputStream`, `populateConnectedDevicePort`,
  `onExternalDeviceConnectionChanged`, `getNominalLatencyMs`,
  `calculateBufferSizeFrames` (encoded formats), plus a few IModule methods
  (mute/volume, sub-interfaces, `setAudioPortConfig`).
* `StreamCommonImpl` / `StreamIn` / `StreamOut` (worker thread, FMQ state
  machine). We implement `DriverInterface`. Read the state machine comments in
  `hardware/interfaces/audio/aidl/android/hardware/audio/core/StreamDescriptor.aidl`
  before touching `StreamMainline.cpp`; note that a `burst` may arrive in
  STANDBY without a prior `start()`.
* `Module::createInstance(R_SUBMIX / BLUETOOTH)` for the software modules. Pass
  a null configuration: `Module` only falls back to the built-in one of its
  type when `mConfig` is null, and the single argument overload passes an empty
  configuration, which silently leaves the module with no ports at all.
* The APEX carries the core HAL only. Setting the `mainline_audio.internal_effects`
  Soong config variable adds the effect service binary and its plug-in
  libraries unmodified, together with their rc and VINTF fragment; their
  `visibility` in `frameworks/av/media/libeffects` and
  `hardware/interfaces/audio/aidl/default/*` was extended to allow this.
  Without it the device supplies `IFactory/default`, normally the legacy
  library wrapper in `../effect/legacy`. Exactly one of the two, never both.

## Passthrough rules

* HDMI passthrough differs a lot between vendors. Driver knowledge (driver
  names, where controls live, HBR behaviour) goes into `passthrough/Quirks.*`
  and `HdmiControl` implementations only, never anywhere else.
* AIDL types appear in `passthrough/Format.*` only; the rest of
  `passthrough/` is AIDL free, like `alsa/`.
* `spdif/` is used through `passthrough/Encoder.*` only.
* DTS-HD and Dolby TrueHD are packed by FFmpeg (`passthrough/FfmpegEncoder.cpp`,
  built only with `ffmpeg_passthrough`), never by code of this repository:
  their IEC 61937 framing (type IV bursts, MAT frames) is defined by
  paywalled or licensed specifications. Do not reimplement it, in particular
  not from memory (the `general` skill). Their transport parameters in
  `passthrough/Format.cpp` follow what the muxer in
  `external/ffmpeg/libavformat/spdifenc.c` sends. Without the option,
  `Encoder::CanPack()` keeps these formats off every profile.
* `StreamMainline` knows nothing about vendors: it gets HdmiControl
  instances from the module's factory (`StreamDeps::make_hdmi_control`) and
  has one passthrough branch per `DriverInterface` method.
* Profiles follow the sink and the PCM device: `PassthroughProfiles()` drops
  a format at a content rate when its IEC 61937 carrier is not among the
  rates / channels of the head's PCM device (`PcmLimits`, queried again with
  `alsa::QueryCapabilities()` when HDMI connects, since HDA narrows the
  device by the ELD only when it is opened, and the ELD lists content rates:
  E-AC-3's 192 kHz carrier is refused with `-EINVAL` by a sink that lists PCM
  up to 48 kHz). A busy device keeps the capabilities probed at start-up.
* The ELD and "IEC958 Playback Default" controls are found by trying the
  quirk's locators in order: PCM interface control with the head's PCM
  device number (HDA ELD, `hdmi-codec`), mixer control with the head's HDMI
  ordinal (HDA IEC958 controls), the only such control of the card (ASoC
  `hdmi-codec` behind a DPCM back-end, whose controls sit on an internal PCM
  numbered after the link, not on the front-end userspace opens). No IEC958
  control: no passthrough on the head. Unknown (non HDA) cards do not try the
  HDA ordinal, which could hit an unrelated S/PDIF control.
* High bit rate (8 channels at 192 kHz of IEC 61937 data): HDA refuses it at
  prepare time (`-EINVAL`) when the pin or display side can not do it, so it
  is `kSupported` there and a refusal turns it off for the head. The pins'
  `HBR` capability (`Pincap` lines of `/proc/asound/card<N>/codec#*`, format
  of the kernel's `hda_proc.c`, `HdaPinDetail()` in `passthrough/Quirks.cpp`)
  only goes into the diagnostics: Tegra 210 does high bit rate with NVIDIA's
  downstream kernel although its pin does not report it, so do not let the
  bit decide
  (`HeadStates`, shared, outlives streams, cleared when HDMI connects).
  Only a refusal of high bit rate itself counts (`PassthroughSink::
  CheckHbrRefusal()`: `-EINVAL` at prepare, or the device not offering 8
  channels at 192 kHz at all, `alsa::TestConfiguration()`); anything else,
  e.g. period / buffer sizes, which the sink retries with the driver's own,
  only fails that stream. `HdmiControl::Hbr()` says what decided (driver
  quirk, card setting, refusal). Other drivers may accept it and
  send garbage (Amlogic I2S to dw-hdmi), so it is off unless the card's
  property forces it. Only the 48 kHz family gets HBR: channel status has no
  code for 705.6 kHz.
* New vendor checklist: read the kernel driver for where the ELD / IEC958
  controls are created and what happens on an HBR attempt, add a quirk
  entry (or, if the table can not express it, an `HdmiControl` subclass
  chosen in `CreateHdmiControl()`), update the README hardware notes.

## Threading

* Binder threads: everything in `ModuleMainline`, `ControlService`,
  `StreamMainline::setConnectedDevices` / `setGain`, `VoiceSession` (own
  mutex) and output route changes. `PcmArbiter` is called from the workers,
  and read by `dump()` and `ControlService`.
* One worker thread per stream (created by `StreamCommonImpl`): all
  `DriverInterface` methods and every `alsa::Pcm` call. A stream's PCM
  handles are never touched from Binder threads. The two exceptions that
  open their *own* PCM on a Binder thread are `IControl.probeHdmi()` (see
  "Control interface") and `VoiceSession`'s hostless voice PCM (see
  "Design decisions"); neither touches a stream's handle.
* Hand-over: `connected_endpoints_` (guarded by `lock_`) + atomic
  `endpoints_updated_`; the worker copies into `active_endpoints_`.
* `InputWorker` waits for a command or route change on the command FMQ's
  event word. Recheck the default `FMQ_NOT_EMPTY` bit in libfmq when
  updating AOSP. Only `StreamInWorkerLogic` consumes and answers commands.
  Close the old capture PCM before changing UCM devices, including when a
  patch is removed without another burst.
* `UcmManager` and `RoutingController` have their own mutexes. Workers
  must drop the stream's `lock_` before calling them. Capture routing
  follows `active_endpoints_` on the reader; output routing follows
  `connected_endpoints_` on Binder threads until worker shutdown.
* `PcmArbiter` has its own mutex and never calls into a stream: a pre-empted
  stream only sees an atomic flag, which its worker polls in `start()` /
  `transfer()`, and it closes its own PCM. The worker calls into the arbiter
  without holding `lock_`. A pre-empting worker sleeps (bounded) while the
  other worker yields, so nothing may make a worker wait for another one
  while it holds a lock the other worker needs.

## Design decisions worth knowing

* Device *types* are chosen so that the default Android policy engine does the
  right thing without configuration: one attached `OUT_SPEAKER` and, if a
  capture path exists, one attached `IN_MICROPHONE` (default flags); wired
  things as external templates the framework connects, everything else as
  addressed `*_BUS` ports that are selectable but never auto-selected. A null
  speaker preserves cardless boot, but a null mic is opt-in (`null_mic`) for
  bring-up; with no input endpoints there is no primary input mix port.
* `plughw:` fallback is what guarantees 16-bit / 48 kHz / stereo everywhere;
  profiles are augmented with that combination even if the hardware does not
  do it natively (`AugmentCapabilities`).
* Input mix ports advertise `maxOpenStreamCount=1` (their active stream
  limit is already 1), so AudioPolicy reuses the opened input descriptor and
  AudioFlinger multiplexes capture clients into one RecordThread instead of
  opening a second HAL stream that would be rejected.
* `StreamInWorkerLogic` goes straight from PAUSED to STANDBY on `flush()`.
  Close the capture PCM on the worker there. The framework can remove the
  patch before flushing, and there is no subsequent `standby()` command.
  Output flush goes to IDLE and still needs a prepared PCM.
* A USB input read returning `-ENODEV` starts a two-second silence
  interval. Standby must not authorize reopening that ALSA card number;
  only a fresh route can do that.
* Mix port profiles are the *intersection* (formats, rates, channel count
  range) of the endpoints they are routed to (`IntersectCapabilities`),
  clamped to a channel window per mix port. The augmentation above is what normally keeps the
  primary ports non-empty, but `FilterCapabilities` (card rates / bits
  properties) runs after it and can remove the common subset. A mix port
  whose profiles end up empty is treated by `Module` / the framework as a
  *dynamic* port, not as an error, so never create one: the primary ports go
  through `OrFallback()` (16-bit 44.1 / 48 kHz, served by the plug layer),
  optional ports are skipped when `HasCommonProfile()` fails. The one
  deliberate exception is `hdmi passthrough`, see below.
* `hdmi passthrough` is dynamic (no profiles) because the policy only asks a
  HAL for a mix port's formats again (`updateAudioProfiles()`) when the port
  had no profiles at all; a placeholder profile does not count, the
  conversion of HAL profiles never marks one as dynamic. Static encoded
  profiles are no alternative either: `getDirectPlaybackSupport()` looks at
  mix port profiles only, so applications would be told the sink decodes
  everything. Two things make the dynamic port work:
  `onExternalDeviceConnectionChanged()` fills it with the connected HDMI
  port's encoded profiles (and IEC 61937) before `Module` would copy all of
  the device's profiles, PCM included, into it, and empties it again on
  disconnection; and `setAudioPortConfig()` applies the first profile to the
  policy's probe (a request without format, channel mask and rate), which
  `Module` would only answer with a suggestion that neither libaudiohal
  (`Hal2AidlMapper`, no retry for DIRECT non-PCM) nor the policy retries.
  The policy then reads the profiles, applies its surround settings and
  reopens with a configuration of its choice. PCM must never be listed on
  the port: AudioFlinger's `SpdifStreamOut` fallback would reopen it as PCM.
* The HAL packs IEC 61937 itself (`passthrough/`, `spdif/`) rather than
  relying on AudioFlinger's `SpdifStreamOut`: that one only knows AC-3,
  E-AC-3 and DTS core, and hides the data as plain PCM, so the HAL could not
  set the non-audio channel status (which HDA also needs to pick the
  non-PCM stream format at prepare time, hence status before open).
* Passthrough positions are content frames (PCM frames written minus the
  delay, scaled by content rate / PCM rate), since AudioFlinger passes the
  position of a direct compressed output on AIDL through unchanged. For
  IEC 61937 input they are frames of `channels * 2` bytes, while the worker
  counts frames of Module's IEC 61937 frame size (2 bytes); refinePosition()
  therefore replaces the worker's count instead of adjusting it.
* FAST is a flag of `primary output` (opt-in through `fast_latency_ms`), not
  a mix port of its own: the policy opens every non-direct mix port at
  start-up, so a separate fast port would be a second mixed stream on the
  same exclusive PCM. AudioFlinger decides about the FastMixer from the
  buffer size alone, so `ConfigurationBuilder` only sets the flag when
  `fast_latency_ms` gives a buffer below the 20 ms normal mixer period (same
  rounding as `Module::calculateBufferSizeFramesForPcm`), and
  `ModuleMainline::getNominalLatencyMs()` returns `fast_latency_ms` exactly
  for the port that carries the flag. Keep the two in sync.
* High resolution output is split off `primary output` (`HraFilter`,
  `kHraOutputCutoff`): the primary port keeps 8 / 16-bit below 88.2 kHz,
  `hra output` (DIRECT | DIRECT_PCM) gets 24 / 32-bit / float at 88.2 kHz and
  above. The combinations in between (e.g. 24-bit at 48 kHz) are on neither.
  For the primary port the split only removes formats / rates as long as
  some remain, so a card restricted to e.g. `bits=24` keeps a usable
  primary output.
  The policy manager never opens a direct output for a linear PCM stereo
  stream up to 192 kHz unless the client asks for one, so normal playback
  always mixes on the primary port.
* Default output promotion (`DeviceInventory::AssignRoles`) never picks HDMI:
  it must stay a template that `WiredAccessoryManager` connects. Extra HDMI /
  DP heads are demoted to bus outputs, so `AssignRoles` remembers them
  (`extra_hdmi_heads`) and skips them when promoting a bus output. Other bus
  outputs (unrecognised UCM devices, a speaker on a secondary card, ...) stay
  promotable. Without a promotable path a null speaker is added.
  The HDMI template's stream backing is selected at routing time from all
  plugged HDMI heads using their ALSA jack controls, not just the head that
  won template priority at start-up. Additional heads remain bus ports.
  `populateConnectedDevicePort` probes that head's PCM once more (the sink's
  ELD narrows it) and builds the device port profiles from it like
  `ProbeCapabilities` / `FilterCapabilities` do at start-up, while the
  passthrough limits use the unadjusted answer. Static mix ports routed to
  HDMI keep their start-up profiles: the policy never asks again for them.
  Promoting a wired template to a default device retains the template so
  framework jack events can still route to it. When UCM has headphone playback
  and headset-mic capture but no headset playback, the headphone path also
  supplies an `OUT_HEADSET` template for four-pole plugs. A UCM mic with a
  detectable jack counts as that headset mic when UCM has none: on a combo
  jack the kernel switches the one "Mic" device between the internal and the
  jack mic, while Android reports a headset.
* Master volume / mute are unsupported on purpose (framework does it
  digitally); mic mute is done by zeroing captured data. The exception is a
  cellular call: the hostless voice path carries no data through the HAL, so
  `VoiceSession` applies the call volume to the RX device's UCM playback
  elements and mutes the TX device's capture switches in hardware instead.
  Playback shares those controls, so it writes back the old volumes and
  unmutes before it releases a device.
* Cellular voice (`ITelephony`, `ModuleMainline::VoiceSession`):
  `DeviceInventory::DiscoverVoicePcm()` picks the first duplex PCM whose
  id / name contains "voice"; `ConfigurationBuilder` exposes the
  `IN_TELEPHONY_RX` / `OUT_TELEPHONY_TX` ports only when it exists (and there
  is at least one input and one output device port). `VoiceSession` owns the
  hostless PCM on Binder threads under its own mutex, closes it around UCM
  route changes so hostless drivers rebind the active port, and follows the
  framework's patches (`SyncTelephonyPatches()` on every `setAudioPatch` /
  `resetAudioPatch` / mode change); in `IN_CALL` without telephony patches it
  follows the patched output for RX and the default mic for TX. Only
  `IN_CALL` opens the PCM.
* USB is handled the AOSP way (templates + `connectExternalDevice` with an
  `alsa` address), not by static enumeration, so that the framework's USB
  stack stays in charge.
* `UcmManager::EnableDevice` disables conflicting devices itself: alsa-lib does
  not.
* A PCM name is not always a `hw:` name. With a use case profile alsa-lib
  returns `_ucmXXXX.hw:card,N` and only `snd_pcm_open()` resolves that prefix,
  against the private configuration of the use case manager. A plugin slave is
  resolved against the global configuration, so anything that wraps a device
  (`Pcm::Open`'s plug fallbacks) has to strip the prefix first. Never gate
  behaviour on the name starting with `hw:`.
* What a device answers to `hw_params_any()` / `test_rate()` is not what it
  accepts in `hw_params()`. On a DPCM card (every Qualcomm QDSP6 one) the
  front-end answers the queries alone and the back-end constraints only apply
  on commit: the q6asm front-end announces 8 kHz - 192 kHz and 1 - 8 channels
  while the back-end can refuse with `-EINVAL`. Hence the plug fallbacks, and
  the pinned hardware rate for the case where the plug layer trusts the same
  optimistic answers.
* Two HAL streams can target the same kernel PCM (the policy keeps
  `primary output` open next to a direct output on the same device). The
  identity of an endpoint's device (`Endpoint::pcm_identity`) comes from
  `snd_pcm_info()` on the probed handle, never from parsing the PCM name, and
  is only arbitrated when the resolved PCM is a `hw` one with a single
  substream. A mixed stream that loses the device plays into the null device
  instead of failing, because the framework would otherwise tear down the
  primary output.
* Initial (dynamic) port configs carry `gain = null`, and
  `ModuleMainline::setAudioPortConfig` strips a value-less gain for ports
  without gain controllers. `Hal2AidlMapper` reuses the device port config it
  got from `getAudioPortConfigs()` as the template for its requests, and
  `Module::setAudioPortConfigGain` rejects any gain on a port without `gains`,
  which fails every stream open ("gains for port N is undefined").
  Only attached ports have initial configs: an initial config for an external
  template makes `Hal2AidlMapper` reuse its port ID after connection, which
  `Module::setAudioPortConfigImpl` rejects as an unconnected template.

## Control interface

* `vendor.mainline.audio.IControl/default` is for the settings app in the
  APEX only; the framework never sees it. It must never change what
  `IModule` reports behind the framework's back: anything that changes ports
  or profiles takes effect through a HAL restart.
* `ControlService` gets the module's state through the read accessors of
  `ModuleMainline`; keep the module free of control specific logic.
* `Endpoint::Key()` names a path for state the control interface keeps
  across restarts. Never key such state by card index or port id, both
  change between boots; mixer values are keyed by card id, control name and
  control index for the same reason.
* Persistent state lives in `/data/vendor/mainline_audio` (`StateStore`),
  created by the APEX's rc file. Its absence (no SELinux label, no /data)
  must only cost persistence, never audio.
* Settings change ports and profiles, so they never apply to a running HAL:
  `SettingsStore` restarts it. New settings are a trial that reverts on its
  own (timeout, repeated failed starts); keep that guarantee for anything
  that can make a device silent. `SettingsStore` must be created before
  `Properties::Load()`, and nothing may run before it that a broken setting
  could crash.
* Output processing runs on the stream's worker thread, between the
  framework's buffer and the PCM write, for PCM output streams only (never
  passthrough). An endpoint whose config `IsIdentity()` gets no processor at
  all, which keeps the unprocessed path exactly as it was. A processor reads
  the stream's channel order and writes ALSA's, so the in-place
  `ReorderChannelsAndroidToAlsa()` only happens after every processor ran.
  Configs change under running streams: the worker compares
  `OutputConfigs::version()` on every start / transfer and reopens its PCMs
  when the channel count changes. The processor must not allocate once it
  has seen the largest buffer.
* `MixerSettings` re-applies stored values from
  `RoutingController::SetDeviceEnabledListener()` on the enabling thread
  with the routing lock held: it must not call back into routing or streams.
* Version 1 of the interface is frozen (`aidl/aidl_api/`); version 2 (HDMI
  diagnostics: high bit rate source and reset, last passthrough attempt,
  `probeHdmi()`, FAST status, silenced streams) is unfrozen: run
  `m vendor.mainline.audio-update-api` after every `.aidl` change and
  `m vendor.mainline.audio-freeze-api` before it ships. Only append to it
  (new methods, new fields at the end), never change what version 1 has.
  The VINTF fragment (`android.hardware.audio.service-aidl.mainline.xml`,
  version 2), the compatibility matrix
  (`aidl/compatibility_matrix.mainline.audio.xml`, `1-2`) and the `-V2-ndk` /
  `-V2-java` library names follow the version. See the `implementing-generic-hals` skill.
* `IControl.probeHdmi()` opens its own PCM on a Binder thread (the other
  Binder-thread PCM owner is `VoiceSession`, see "Design decisions"): it
  takes the head's device from the `PcmArbiter` as a mixed client
  (it never pre-empts a stream), opens and closes it with each IEC 61937
  configuration (`passthrough/Probe.*`) and records nothing, so it changes
  neither the streams nor what `IModule` reports.

## Framework Interaction (AOSP source)

When you need to check how the framework talks to this HAL, look at:

- `hardware/interfaces/audio/aidl/android/hardware/audio/core/` - the
  `IModule`/`IConfig`/`StreamDescriptor` AIDL interface this HAL implements.
- `hardware/interfaces/audio/aidl/default/` (example HAL) - `Module`,
  `StreamCommonImpl`/`StreamIn`/`StreamOut` this directory subclasses (see
  `## Reused from the example HAL` above); read this before touching
  `ModuleMainline.cpp` or `StreamMainline.cpp`.
- `frameworks/av/media/libaudiohal/impl/DeviceHalAidl.*`,
  `StreamHalAidl.*`, `Hal2AidlMapper.*` - the framework-side client that
  calls `IModule`/streams and maps AIDL ports/patches to the legacy
  `audio_devices_t`/`audio_patch` world.
- `frameworks/av/services/audiopolicy/` - the policy engine that decides
  routing/port selection; consumes `config/audio_policy_engine_configuration.xml`
  installed by this HAL (schema in
  `hardware/interfaces/audio/aidl/default/config/audioPolicy/engine/`).
- `frameworks/av/services/audioflinger/` - opens streams and drives the
  data path on top of `libaudiohal`.

## When adding a property

1. Add the field to `struct Properties` with a comment and default.
2. Read it in `Properties::Load()` (through `Source`, so that a stored
   setting overrides it) and print it in `ToString()`.
3. Add its `Spec` to `GlobalSpecs()` (or `CardSpecs()`) and its value to
   `Properties::Values()`: that is what the settings app lists and what
   `IControl.applySettings()` accepts. The spec's range must be the one
   `Load()` clamps to.
4. Document it in the README table.

## Quick sanity checks (on a device)

```sh
adb shell dumpsys android.hardware.audio.core.IModule/default | head -80
adb logcat -s MainlineAudio_Inventory MainlineAudio_Ucm
adb shell cat /proc/asound/cards
```

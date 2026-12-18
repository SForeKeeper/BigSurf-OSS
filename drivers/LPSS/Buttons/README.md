# Modern Surface platform buttons

`PlatformButtons.kext` matches `MSHW0040`, validates the modern OEM `_DSM`
revision and parses its six paired GPIO resources. It does not enable the legacy
TypeCover button driver. Saved SSDT16 maps power to GPI5 pin 28, volume up to
GPI1 pin 27 and volume down to GPI1 pin 29. Runtime resource-source paths, not
first-provider selection, determine binding.

The consumer retries missing providers once per second. It claims/configures all
three pins before enabling interrupts; partial failures unregister all claims.
The GPIO callback increments a counter under the provider's lock and schedules a
thread call that wakes the private workloop, as Linux `gpio_keys` samples only after
an edge. The workloop samples raw input every 10 ms while a 50 ms debounce
(`soc_button_array`) is pending or a button is held, and otherwise once per second
as a backstop. Buttons are active-low, as `soc_button_MSHW0040` declares. Samples are never
reported as interrupt evidence. Provider loss or PM-off releases held HID state
and registrations; PM-on retries binding. With `bigsurf-s0ix=1`, the validated
GPI5 power button stays registered until the GPIO parent has captured its wake
status. The wake press is consumed through release before normal power-key
input resumes. `PowerKeyWakeArmed` and `PowerKeyWakeArmStatus` report the
GPIO driver's arm result.

The default personality is **counter-only** (`EnableButtonInput=false`). It
publishes no HID child. The explicit input variant publishes consumer volume bits
and Generic Desktop System Power Down, leaving the OS/lane H to choose power
policy. It creates no IOHIPointing/TrackpointDevice. Held input is neutralized on
loss and shutdown; the HID child survives temporary provider loss.

With input enabled, `setProperties` (administrator only, one OSString alone in
the dictionary, applied on the work loop) takes `PowerKeyAction`
(`lock-screen` Ctrl+Cmd+Q, the default; `native-power` System Power Down
while hibernation is armed (#436: the root domain's `Hibernate Mode` is 25 and
`SleepDisabled` is not true, as `surface.py hibernate arm` sets them), otherwise
Ctrl+Cmd+Q; `PowerKeyHibernateArm` shows the last such press's reading;
`count-only`) and `VolumeChordAction` (`none`, the default; `screenshot`: both
volume buttons within 150 ms send one Cmd+Shift+3 tap and no volume bits). Both
are published back; `VolumeChordCount` counts chords. The decision logic is
`ButtonPolicy`/`VolumeChord` in `ButtonReports.hpp`.

```sh
python3 -I tools/test-lpss-buttons.py
python3 -I tools/build-lpss-buttons.py \
  --gpio-binary build/ef-gpio-001/LunarGPIO.kext/Contents/MacOS/LunarGPIO \
  --output build/buttons-counter
# Build separately; deploy only after the counter test has physically passed:
python3 -I tools/build-lpss-buttons.py \
  --gpio-binary build/ef-gpio-001/LunarGPIO.kext/Contents/MacOS/LunarGPIO \
  --enable-input --output build/buttons-input
```

The build verifies the pinned SDK, x86_64 bundle, GPIO exports and frozen source
inputs. Require LunarGPIO 0.3.0. Use `tools/prepare-ef-kit.py` for baseline-derived
F kits; no command above installs anything.

On the Surface, first verify each `PowerInterruptCount`, `VolumeUpInterruptCount`
and `VolumeDownInterruptCount` increments only for its button; a changing
`ButtonHeldMask` from polling alone does not qualify GPIO IRQ delivery. Check
individual/simultaneous presses, no interrupt storm, release after provider loss,
then the input variant's OS behavior. All physical acceptance remains unperformed.
Portable tests exercise resource/debounce code, not IOKit lifetime or interrupt
scheduling. Do not unload a bundle while its callbacks are exercised.

The builder also overlays the two IOHIDDevice slots used by the captured target kernel and verifies all imports against that collection plus the explicit GPIO provider. The pinned SDK is not modified. Earlier offline builds without this import check are superseded.

# Per-car files

What the vehicle microcontroller (VMCU) of one car would tell the SoC. Use one
with `VEHICLE=vehicles/de.conf ./run.sh`; the default is `us.conf`.

**All values were chosen by us.** No real car or unit was read. Numbers, names
and meanings come from the unmodified firmware: the configuration from the
tables of `VS_DiagService` and their descriptions in `HMI_AL`, the frames from
the decoders of `VS_CANShadow`. The firmware itself is never changed.

One statement per line, `#` starts a comment:

| Statement | Meaning |
|---|---|
| `vmcu-version TEXT` | software version of the VMCU; `VS_DiagService` asks only for the values that this version knows |
| `config OID VALUE` | one configuration value ("DE bit", as-built data): minor number of object 160 |
| `config-other VALUE` | all values that are not listed; without it the VMCU answers "not supported" |
| `frame ID B0 .. B7` | the last content of a CAN frame that some ECU sends, in hexadecimal |
| `acm-fm`, `acm-am` `LOW HIGH STEP` | there is an audio control module, and its tuner has this range and raster (MHz, kHz). It refuses what is outside of the range; what is off the raster is tuned to and logged, because nobody knows what a real one does |
| `acm-rds 1` | it decodes RDS |
| `station fm\|am FREQ [PI PTY NAME]` | something to receive |

A frame that is not listed is one that no ECU sends. If the SoC asks to be told
about a missing frame, it is told so after three seconds.

New configuration values take effect at the second start: services read them
from STATE before the VMCU has answered, and `VS_DiagService` then stores the
new ones there.

Which frame carries day or night depends on the car: with the American
illumination strategy it is 0x3b3, with the European one the display mode is
published only when 0x288 or 0x2fd arrives. Without them the HMI stays in its day
colours.

While the machine runs, `qom-set /chardevs/vmcu can-frame "0x3b3 10 0 0 0 0 0 0 0"`
in the monitor sends another value, and `qom-set /chardevs/vmcu ignition false`
turns the ignition off.

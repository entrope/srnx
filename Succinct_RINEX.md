# Succinct RINEX File Format

## General Overview

### Format Version

This file describes revision 2.0 of the Succinct RINEX (SRNX) file
format.
Chunks that are only needed to read or write files of earlier revisions
are described in [Appendix A](#appendix-a-legacy-formats).

### Acknowledgments

The author (Michael Poole) recognizes and thanks
Tomás Correia ([RinexPress](https://github.com/Toolbloxindex/RinexPress/))
as the source of notable compression-improving ideas in SRNX 2.0:

- modeling receiver clocks, as done by the [RCLK](#rclk-chunk) chunk;
- using a error-fitting filter, an enhancement in [SOC3](#soc3-chunk)
  (noting that SRNX's version is simplified compared to RinexPress);
- using rational scales rather than strictly integer scales;
- additional candidates for prediction source columns; these were allowed
  by SRNX 1.x but not used in the implementation.

### Introduction

The SRNX file format is a binary format that allows fast sequential
access to RINEX-like observation data on a per-signal basis, while still
being small compared to either raw RINEX or Hatanaka-compressed RINEX
files.

An SRNX file consists of a sequence of chunks, optionally followed by a
file-level digest to detect accidental corruption of the file.

Each chunk is identified by a four-byte tag (FOURCC).
The length of the chunk payload follows the FOURCC tag, allowing quick
seeks to chunks.
The chunk payload follows the payload length.
After the chunk payload is an optional per-chunk digest; when present,
this is calculated over the concatenation of the FOURCC, the payload
length, and the payload.

In most contexts, integers are encoded using little-endian base-128
representation.
When the integer is inherently unsigned, such as when it represents the
length of a chunk's payload, this is called ULEB128.
In a ULEB128 byte sequence, the seven least significant bits of each
byte correspond to the seven next least significant bits of the integer.
The most significant bit of each non-terminal byte is set, and the most
significant bit of the final byte is cleared.

To encode a signed integer in SLEB128, it is shifted left one bit and
xor'ed with a value consisting of the sign bit shifted right infinitely,
and the result is encoded as a ULEB128 value.
Odd ULEB128 values correspond to negative SLEB128 values, and the upper
bits indicate the magnitude of the value.
Google's Protocol Buffers refers to this as ZigZag encoding.

Every ULEB128 value MUST be less than 2^64, and every SLEB128 value MUST be
at least -2^63 and less than 2^63, unless a smaller limit is given.
Neither encoding may be longer than ten bytes.
A writer SHOULD use the shortest encoding of each value, but a reader MUST
accept longer ones (which end with one or more zero groups of seven bits) of
up to ten bytes.
A reader SHOULD report an error for a value that breaks these limits, or that
does not end within the chunk's payload.

Many chunks contain an "offset" of a different chunk within the SRNX file.
Each offset is encoded in ULEB128 as the byte offset from the start of
the file.

Conversion to and from SRNX format often changes the file contents, but
preserves the semantics.
For example, it ensures newlines are in Unix format, does not preserve
the order of satellites observed in each epoch, does not preserve
leading zeros in observation values, and writes satellite numbers with
two digits (`G03`) even if the original file had a blank (`G 3`).

### Mandatory and Prohibitive Words

The key words MUST, MUST NOT, SHOULD and MAY are intended to be
interpreted as described in [RFC 2119](https://tools.ietf.org/html/rfc2119)
when, and only when, they appear in all capitals.

### Version Numbers

The version numbers describe what a reader needs in order to reconstruct
the RINEX observation file.

- The *major* version increases when a reader of the previous major
  version could misinterpret a file, or could not reconstruct its RINEX
  text.
  This includes a change to the format of an existing chunk, and a new
  chunk that takes the place of one that other chunks depend on.
- The *minor* version increases for additions that do not have that
  effect.

A reader MUST reject a file whose major version it does not support.
A reader MUST NOT reject a file only because its minor version is
greater than the reader knows.

A reader MUST ignore any chunk whose FOURCC it does not recognize, except
that it MUST report an error if it needs to decode an unrecognized chunk
that a recognized chunk refers to.

The revisions so far are:

- 1.0, the original format.
- 1.1, which added the [`SOC2`](#soc2-chunk) chunk.
  This is an exception to the rules above, because a revision 1.0 reader
  cannot decode the observations that it holds.
- 1.2, which is an obsolete name for
  [files with `EPO2`](#files-marked-as-version-12).
- 2.0, which added the chunks that are marked as such
  [below](#srnx-fourcc-codes).

A file that uses only the chunks of an earlier revision
remains a valid file of that revision.

Earlier editions of this document required readers to reject files with
a newer minor version, and some readers do so.

### SRNX FOURCC Codes

In the following table, Count indicates how many times the chunk may
occur in a single SRNX file, and Since is the first revision that has the
chunk.

| FOURCC | Count | Since | Description |
| :----: | :---: | :---: | :---------- |
| [SRNX](#srnx-chunk) | 1 | 1.0 | Succinct RINEX header |
| [RHDR](#rhdr-chunk) | 1 | 1.0 | RINEX (2.x, 3.x or 4.x) file header |
| [EPO2](#epo2-chunk) | 0..1 | 2.0 | Epoch record information |
| [RCLK](#rclk-chunk) | 0..1 | 2.0 | Receiver clock |
| [EVTF](#evtf-chunk) | Any | 1.0 | Special event flag and data |
| [SOC3](#soc3-chunk) | Any | 2.0 | Satellite observation code data, version 3 |
| [SATE](#sate-chunk) | Any | 1.0 | Satellite observation metadata |
| [SDIR](#sdir-chunk) | 0..1 | 1.0 | Satellite directory |

[Appendix A](#appendix-a-legacy-formats) describes these chunks:

| FOURCC | Count | Since | Description |
| :----: | :---: | :---: | :---------- |
| [EPOC](#epoc-chunk) | 0..1 | 1.0 | Epoch record information, in version 1.x |
| [SOC2](#soc2-chunk) | Any | 1.1 | Satellite observation code data, version 2 |
| [SOCD](#socd-chunk) | Any | 1.0 | Satellite observation code data |

The first chunk of an SRNX file MUST be `SRNX`.
The second chunk of an SRNX file MUST be `RHDR`.
A file MUST NOT have both an `EPOC` and an `EPO2` chunk: a file of major
version 1 uses `EPOC`, and one of major version 2 uses `EPO2`.
In the rest of this document, the *epoch chunk* is whichever of the two
is present.
If neither is present, the file has no epochs, special events or
observations, only a header.
It then MUST NOT have any `EVTF`, `RCLK`, `SATE`, `SOCD`, `SOC2` or `SOC3`
chunks.
A reader MUST accept such a file, and treat it like one whose epoch chunk
has a count of zero.

Additional chunks, if any are present, MAY appear in any order, but:

- The epoch chunk, if present, SHOULD be the third chunk.
- The file SHOULD store `EVTF` chunks consecutively.
- The `RCLK` chunk, if present, MUST be the next chunk after the epoch
  chunk, because no other chunk gives its offset.
- The order of the first table above means most offsets point "backwards"
  in the file, simplifying the creation of the SRNX file.
- Chunks with different FOURCC codes MAY be interleaved.
  This is helpful in reducing the offsets stored in the `SATE` chunks.

### Zero Values

Generally, values that are explicitly zero in an input file SHOULD be
represented as explicit zeros, rather than absent or missing values,
in SRNX.
The RINEX specifications say that missing or unknown data may be
represented as zero, but zero values are often meaningful for LLIs and
for Doppler measurements (especially for geostationary satellites).

## Chunk Payload Definitions

### SRNX Chunk

The `SRNX` payload consists of five ULEB128 values and optional padding,
in this order:

1. A major version identifier: 2 if the file contains any chunk that the
   tables [above](#srnx-fourcc-codes) mark as 2.0, or 1 otherwise.
   A writer MUST follow this rule, but a reader MUST also accept 2 in a file
   that has only a header, and so has none of those chunks.
1. A minor version identifier: 1 if the major version is 1 and the file
   contains any `SOC2` chunk, or 0 otherwise.
1. A per-chunk digest identifier, from [below](#digest-identifiers).
1. A file-level digest identifier.
1. The file offset of the `SDIR` chunk, or zero if there is no such chunk.
1. Optional padding, which MUST be zero when writing, and MUST be ignored
   when reading.

The per-chunk and file-level digest identifiers identify a message
digest or checksum function.
The per-chunk digest is described above; the file-level digest is
calculated over file from the start of the SRNX FOURCC until just before
the file-level digest.
(The length of the file for the file-level digest should be derived from
an external source, such as the file system that holds the SRNX file.)

When creating the SRNX file, the offset of the `SDIR` chunk might be
unknown until all the other chunks are written.
Padding in this chunk provides for enough space to store that offset
once it is known.

### RHDR Chunk

The `RHDR` payload is simply the RINEX 2.x, 3.x or 4.x file header,
including the newline following the END OF HEADER label.
Each newline is represented as a single line feed (LF, '\n'; Unix style).

### EPO2 Chunk

The `EPO2` payload describes the epochs with observations, which are those
with epoch flag 0 or 1.
It consists of a ULEB128 count of those epochs, epoch spans covering that
count, run-length-encoded (RLE-encoded) receiver clock offsets, and a list
of [restarts](#restarts).
A zero count has nothing after it; such a file may still contain `EVTF`
records.
For a RINEX 2.x-based file, the clock offsets SHOULD be omitted, which
(as described below) implies they are all zero, unless there are restarts.

Each epoch span consists of a SLEB128 interval between epochs, the
ULEB128 count-minus-1 of epochs in the span, the date, and the initial
time-of-day, in that order.

A negative interval represents the negated number of seconds between epochs.
A positive interval represents the interval in seconds times 1e12.

The ULEB128 for date is year times 10000 plus month times 100 plus day.
Years less than 100 are interpreted as in RINEX 2.x, and a year MUST NOT
be greater than 9999.

The ULEB128 for the initial time-of-day is hours times 1e16 plus minutes
times 1e14 plus seconds times 1e12.

When adding the interval to the previous epoch's timestamp, minutes and
seconds that are at least 60 MUST carry into the next higher unit,
except at the end of the day (to allow for representing 23:59:60 plus
any fraction as a leap second).
An interval may carry more than one minute (or hour) at a time: for
example, an interval of 300 seconds steps 00:00:00 to 00:05:00.
A step that crosses midnight therefore depends only on the time of day it
leads to: 24:00:00 plus any fraction less than one second stands for 23:59:60
plus that fraction, even if the step is from an earlier minute.
For example, an interval of 120 seconds steps 23:58:00 to 23:59:60.
A timestamp greater than or equal to 23:59:61 is illegal, except as follows.

The initial time-of-day of a span is not adjusted, so 23:59:60 and
24:00:00 are different initial times.
Some RINEX files use 24:00:00 for the end of a day.
A span MAY therefore have an initial time of exactly 24:00:00, but only
if it has a single epoch, because no step may start from that time.
(It has the same time `t` for [predictors](#times-for-rate-predictors) as
23:59:60 and as 00:00:00 of the next day.)
A writer MUST NOT write any later time, and SHOULD report an error for an
input that has one.
A reader MAY accept later initial times unchanged, for compatibility with
files from writers that did not check this, but MUST NOT accept a step
that leads to 23:59:61 or later.

The first epoch in each day MUST start a new span within the epoch chunk.

The earliest and latest epochs in an `EPO2` chunk MUST be less than 2^63
picoseconds (about 106.75 days) apart, so that the difference between
any two of its timestamps fits in a signed 64-bit integer.

The RLE-encoded receiver clock offsets are stored as a receiver clock
offset, represented as SLEB128 of the original value times 1e12,
followed by a ULEB128 count-minus-1 that indicates the repeat count.
If there are fewer receiver clock offsets than epochs in the epoch chunk,
the remaining receiver clock offsets are zero.

The number of satellites observed in each epoch is not directly
represented in the SRNX file.

#### Restarts

Epoch flag 1 means that the receiver's power failed between the previous
epoch and this one.
Such an epoch has observations like any other, so its observations are
coded with the rest, and may be used for delta coding and prediction.
Only its flag is special.

If any epoch has flag 1, the receiver clock offsets MUST cover every epoch,
even if they are zero.
The rest of the payload is then a ULEB128 value for each epoch with flag 1,
in increasing order of epoch index: the number of epochs with flag 0
between it and the previous epoch with flag 1 (or the start of the file,
for the first).
Every epoch that is not listed has flag 0.

For example, if five epochs have no clock offsets, and the second and
fourth have flag 1, the values after the epoch spans are `0 4 1 1`: one
run of five (4+1) zero offsets, and then one epoch before each restart.

#### Picoseconds

RINEX 4.02 allows an epoch record to append five more digits to its
seconds field (which is then floored, rather than rounded, to 1e-7
seconds), giving picosecond resolution.
When converting to RINEX, a reader SHOULD write the extra digits for every
epoch if any epoch's time is not a multiple of 1e-7 seconds, and otherwise
SHOULD NOT write them for any epoch.

### RCLK Chunk

The `RCLK` payload holds one or more *clock columns*, each with a value
for every epoch in the epoch chunk.
`SOC3` chunks of any satellite can use them as a
[predictor](#predictor) (kinds 3 and 4).
It consists of:

1. The ULEB128 count-minus-1 of columns.
   There MUST NOT be more than 16 columns.
1. For each column, a ULEB128 length in bytes, and then that many bytes of
   [packed values](#packed-values), as with predictor kind 0, for the epochs
   of the file rather than of one satellite.

Epochs include any that have no satellites.
A column MAY have absent values.

The format gives no meaning to the values, because each `SOC3` chunk
says how to scale them.
They are not a clock offset that a user of the data should apply.

A decoder needs only this chunk, besides those that it needs anyway, to
decode a `SOC3` chunk that uses a clock column.
It SHOULD keep the decoded columns to use for other satellites.

#### Clock encoder guidance

An error of the receiver's clock changes all its carrier phases together,
in proportion to their frequencies, and likewise its Doppler.
The signals that are predicted from carrier phase have the same error as
their reference, so only the reference itself needs the clock.
Doppler needs a column of its own, because it depends on the clock's rate
at one moment, while the rate of a carrier phase is an average.

Delta coding removes whatever changes smoothly from a signal, so a column
only needs to follow the unpredictable part of the clock.
`rnx2srnx` finds this for carrier phase as follows:

1. Convert each satellite's reference phase to cycles of one frequency,
   and take third differences over sets of four regularly spaced epochs.
1. At each epoch with at least three such satellites, take the mean over
   satellites, leaving out those far from the median, such as after a
   cycle slip.
1. Average each satellite's differences from that mean over several
   minutes, subtract this from its third differences, and repeat the
   previous step.
1. Sum the results three times, to undo the differences.
1. Round the column to a step (its scale) that is small beside the noise
   of one satellite's phase.
   A coarser step makes this chunk smaller, but adds noise to every
   signal that uses it.

For Doppler, it does the same with the differences between Doppler and
its kind 2 predictions, without taking third differences or summing.

An encoder SHOULD omit a column that does not save more than its size,
which is typical for a receiver with a very stable external clock.

### EVTF Chunk

The `EVTF` payload consists of an epoch index, followed by one complete
record with epoch flag 2 through 6 in standard RINEX format, including
all newlines. Flag 6 uses the observation-record layout: the epoch
header includes the satellite list where required, and all satellite
observation or cycle-slip fields follow, including continuation lines,
receiver clock offset, LLI and SSI fields. CRINEX input MUST be decoded
to RINEX text before storing it here.

A flag-6 record MUST NOT also be represented in the epoch chunk or in
any chunk of observations.
Its values do not participate in scaling, delta encoding, cross-signal
prediction or predictor state updates.
Reading EVTF does not reset a predictor.

A record with epoch flag 1 MUST NOT be stored in `EVTF` in a file of major
version 2, because it is an ordinary epoch with a
[special flag](#restarts).
Files of major version 1 [do so](#restarts-in-evtf).

The epoch index is a ULEB128 indication of where the event record
exists relative to the epochs in the epoch chunk: 0 indicates before the
first epoch, 1 indicates between the first and second, and so
forth. A value equal to the epoch chunk's epoch count indicates a
trailing event, and the index MUST NOT be greater than that.
Multiple EVTF records may share an index and timestamp; their original
relative order MUST be preserved. EVTF records themselves do not
increment this index.

`EVTF` chunks SHOULD be stored in order of increasing epoch index.

As in the `RHDR` chunk, each newline is represented as a single LF.

#### Changes of observation types

A special event record (epoch flag 2 through 5) may hold a
`# / TYPES OF OBSERV` (RINEX 2) or `SYS / # / OBS TYPES` (RINEX 3 and 4)
record, which changes the observation codes, and their order, in the
observation records that follow it in the RINEX file.
As in CRX2RNX, such a record is one that has a count in its first six
columns (RINEX 2) or a satellite system in its first column (RINEX 3
and 4); it replaces the codes of every system (RINEX 2) or of that
system (RINEX 3 and 4), and any continuation lines follow it.

`SATE`, `SOCD`, `SOC2` and `SOC3` always refer to observation codes by their
index in `RHDR`, so every code listed by such a record MUST be one of
`RHDR`'s codes for the system, and no code may be listed twice.
An observation of a code that is not listed is absent.
Flag-6 records in `EVTF` hold their fields in the order in effect where
they occur.
A reader that writes RINEX observation records (including those it
decodes from `EVTF`) MUST apply these records, in file order, and write
the codes in effect for each record.

### SOC3 Chunk

The `SOC3` payload holds the observations for a single combination of
satellite and observation code.
It can predict its values from another observation code of the same
satellite or from the receiver clock, and predict its signal-strength
indicators from a signal-strength observation.

It consists of the following, in this order:

1. The [observation name](#observation-name).
1. A ULEB128 count-minus-1 of observations.
1. [Loss-of-lock indicators](#loss-of-lock-indicators).
1. A ULEB128 [mode](#mode) value, which selects the SSI reference
   and the predictor kind.
1. [Signal-strength indicators](#ssi-coding).
1. The [predictor](#predictor) fields, if any.
1. [Packed values](#packed-values), up to the end of the payload.

In this section, the *satellite epochs* are the epochs in which the
satellite is present according to its `SATE` epoch presence data, in the
order of the epoch chunk; `k` indexes them from zero.
This need not be the order of their timestamps, because a receiver's clock
can step backward.
A *reference* is another observation code of the same satellite,
identified by its zero-based index in the `RHDR` list of observation
codes for the satellite's system (the same order as the `SATE` file
offsets).
Reference values are the reference's decoded observation values in
milli-units, after scaling and after any prediction of its own.

#### Observation name

The observation name is stored as an eight-byte name, with the satellite
name in the first three bytes, a zero ('\0') pad, the signal name in the
next two or three bytes (depending on RINEX version), and zero ('\0')
padding to fill out the eight bytes.

#### Loss-of-lock indicators

Loss-of-lock indicators (LLIs) are represented with a ULEB128 length of
the compressed LLIs, in bytes of file content.
The compressed LLIs are run-length encoded.
The permitted LLI symbols are the eleven characters `" 0123456789"`.
Each run is encoded as a single ULEB128 value equal to
`(count - 1) * 11 + idx`, where `idx` is the zero-based index of the
symbol within `" 0123456789"` (0 for space, 1 through 10 for `'0'`
through `'9'`), and `count` is the run length.
An encoder MUST reject any LLI symbol that is not in this alphabet.

If the total number of encoded LLIs is smaller than the number of
observations given for the signal, the remainder are spaces (' ').

There is an LLI and an SSI for every satellite epoch, even if the
observation is absent then, because RINEX allows a blank observation
to have indicators.
A program that converts to or from SRNX SHOULD preserve these.
A signal with indicators but no values at all still has a chunk, whose
values are one gap.

#### Mode

The mode value is `(s << 3) | k`:

- `s` selects the SSI reference: zero means there is none, and a
  nonzero value `j + 1` names reference `j`, which MUST be a
  signal-strength (`S`) observation code other than this chunk's.
- `k` is the [predictor](#predictor) kind, from 0 to 4.
  The values 5 to 7 are reserved.

#### SSI coding

Signal-strength indicators (SSIs) are represented like loss-of-lock
indicators: a ULEB128 length of the compressed SSIs in bytes, and then
runs that are each encoded as a single ULEB128 value.

- Without an SSI reference, the runs use the same eleven symbols, and
  each is encoded as `(count - 1) * 11 + idx`.
- With an SSI reference, there are twelve symbols, and each run is
  encoded as `(count - 1) * 12 + idx`.
  Symbols 0 through 10 are the same eleven.
  Symbol 11 means the *predicted SSI* at that satellite epoch: the digit
  `max(1, min(9, floor(s / 6000)))`, where `s` is the reference value
  in milli-units (thousandths of dB-Hz for RINEX 3).
  Symbol 11 MUST NOT be used at a satellite epoch where the reference
  value is absent.

In both cases, SSIs beyond the encoded runs are spaces.

The predicted SSI follows the RINEX 3 definition of signal strength
indicators in steps of 6 dB-Hz.
Receivers that use a different mapping simply do not benefit from an
SSI reference; an encoder SHOULD use one only when it is smaller.

#### Predictor

The predictor kind comes from the mode value, and its fields follow the
signal-strength indicators.

| Kind | Fields | Prediction |
| :--: | :----------------- | :---------------- |
| 0 | none | none: every present value is coded directly |
| 1 | ULEB128 reference `j`, SLEB128 `num`, ULEB128 `den` | `R[k] * num / den` |
| 2 | ULEB128 reference `j`, SLEB128 `num`, ULEB128 `den`, ULEB128 stencil, ULEB128 `max_span` | `(R[b] - R[a]) * U * num / ((t[b] - t[a]) * den)` |
| 3 | ULEB128 clock column `c`, SLEB128 `cnum`, ULEB128 `cden` | `K[k] * cnum / cden` |
| 4 | the fields of kind 2, then those of kind 3 | the sum of those of kinds 2 and 3 |

`R[k]` is the value of reference `j` at satellite epoch `k`.
`K[k]` is the value of column `c` of the [`RCLK`](#rclk-chunk) chunk at
the file epoch that is satellite epoch `k`.
`den` and `cden` MUST be at least 1.
Kind 1 predicts from the reference's value; kind 2 predicts from the
reference's rate of change.

For kind 2, the stencil selects satellite epochs `a` and `b`: 0 means
`a = k - 1, b = k` (backward difference), 1 means `a = k - 1, b = k + 1`
(central difference), and 2 means `a = k, b = k + 1` (forward
difference); other stencil values are reserved.
`t[k]` is the [time](#times-for-rate-predictors) of satellite epoch `k` in
units of `1/U` seconds, where `U` is 10^12 with an `EPO2` chunk and 10^7
with an `EPOC` chunk.
`max_span` is in the same units; zero means unlimited.

The prediction `q[k]` is in units of the [scale](#scale) of the packed
values, `snum / sden`.
To compute it, multiply `num` (and `cnum`) by `sden` and `den` (and
`cden`) by `snum`, and then use the formula in the table.
The products MUST fit in signed 64-bit integers for `num` and `cnum`, and
unsigned 64-bit integers for `den` and `cden`.

Predictions MUST be computed exactly, with intermediate products held in
at least 128-bit signed integers, and the division rounded to the
nearest integer, with ties rounded away from zero.
For kind 4, each of the two parts is rounded like this before they are
added.

A prediction is *available* at satellite epoch `k` when:

- for kind 1, `R[k]` is present;
- for kind 2, `a` and `b` are both satellite epochs, `R[a]` and `R[b]`
  are both present, `t[b] > t[a]`, either `max_span` is zero or
  `t[b] - t[a] <= max_span`, and `(R[b] - R[a]) * U * num` (with `num`
  multiplied as above) fits in a 128-bit signed integer;
- for kind 3, `K[k]` is present;
- for kind 4, the predictions of kinds 2 and 3 are both available.

The reference MUST NOT be the observation code of this chunk.
If the reference's own chunk also has a reference (predictor kind 1, 2 or
4), that chunk's reference MUST NOT have one, so a prediction chain is at
most two steps long and cannot be cyclic.
An SSI reference is not part of the prediction chain, because it does
not affect observation values.
A reference's chunk MAY be a `SOC2` or `SOCD` chunk.

The intended uses are carrier-phase observations predicted from a
reference carrier phase on another frequency (kind 1, `num / den` equal
to the frequency ratio), pseudoranges predicted from carrier phase
(kind 1, `num / den` equal to the reference's wavelength in metres per
cycle), Doppler predicted from the rate of a carrier phase (kind 2,
`num / den` equal to minus the frequency ratio), and pseudoranges or
Doppler predicted from another signal of the same type (kind 1,
`num / den` equal to one for pseudoranges or the frequency ratio for
Doppler).
See the [encoder guidance](#encoder-and-reader-guidance) below.

##### Times for rate predictors

The epoch chunk gives each epoch a date and a time of day, `hh:mm:ss`, where
`ss` can include a fraction.
Its time for predictor kinds 2 and 4 is

`t = U * (86400 * days + 3600 * hh + 60 * mm + ss)`

where `days` is the number of days in the Gregorian calendar from any fixed
date to the epoch's date.
(Only differences of `t` matter.)
Every day counts as exactly 86400 seconds, even if it has a leap second, so
`t` is not always elapsed time: 23:59:60 has the same `t` as 00:00:00 of the
next day.
A prediction that would need the rate between two such epochs is not
available, because `t[b] > t[a]` is false.

For example, these five epochs are one second apart, and include a leap
second.
With `num = den = 1` and `max_span = 0`, the predictions for each stencil
are as follows, where a dash means that there is none:

| `k` | Epoch | `t[k] / U` | `R[k]` | Stencil 0 | Stencil 1 | Stencil 2 |
| :-: | :------------------ | :-: | --: | --: | --: | --: |
| 0 | 2016-12-31 23:59:58 | `T` | 0 | - | - | 100 |
| 1 | 2016-12-31 23:59:59 | `T + 1` | 100 | 100 | 100 | 100 |
| 2 | 2016-12-31 23:59:60 | `T + 2` | 200 | 100 | 200 | - |
| 3 | 2017-01-01 00:00:00 | `T + 2` | 300 | - | 200 | 100 |
| 4 | 2017-01-01 00:00:01 | `T + 3` | 400 | 100 | - | - |

If `days` counts from 1970-01-01, then `T` is 1483228798.

#### Packed values

*Packed values* represent a sequence of values, any of which may be
absent.
The [`RCLK`](#rclk-chunk) chunk also uses them.
They consist of the following, in this order:

1. A ULEB128 encoding schema: the sum of the delta order `n` (0 to 7), 8 if
   there is a scale, and 16 if there is a filter.
   Other bits are reserved, and MUST be zero.
1. The [scale](#scale), if the schema says that there is one.
1. The [filter](#filter), if the schema says that there is one.
1. The [gaps](#gaps-and-unpredicted-values).
1. The [unpredicted values](#gaps-and-unpredicted-values), if the predictor
   kind is not zero.
1. The ULEB128 length in bytes of all the blocks.
1. The [blocks](#blocks).
1. The [tokens](#tokens), up to the end of the packed values.

The values that are neither in a gap nor unpredicted are the *coded
values*.
There is one block sequence and one token sequence for all of them, and
gaps and unpredicted values do not interrupt these.
To decode the coded values:

1. Combine blocks and tokens to get one integer `e[i]` for each coded value.
1. If there is a filter, reverse it to turn each `e[i]` into `d[i]`.
   Otherwise, `d[i] = e[i]`.
1. Sum `n` times: repeat `d[i] = d[i] + d[i-1]` for all `i` in increasing
   order, with zero before the first value.
1. Put the results at the places that are not in a gap and, if the
   predictor kind is not zero, have a prediction available.
1. Add the prediction `q[k]`, if any.
1. Multiply by the scale.

The sums and the filter's results are signed 64-bit integers that wrap: they
are modulo 2^64, from -2^63 to 2^63 - 1.
This also applies to sums of unpredicted values, to a prediction after it is
rounded, and to adding a prediction.
The product with the scale is computed exactly and then rounded.
A writer MUST NOT write a value for which this result does not fit in a signed
64-bit integer, and what a reader does with one is undefined.
A present value MUST NOT be -2^63 after multiplying by the scale, so that a
reader can use that number to mark absent values.

#### Scale

The scale is a ULEB128 `snum`, from 1 to 1,000,000,000, and a ULEB128
`sden * 2 + r`, where `sden` is from 1 to 1,000,000 and `r` is 0 or 1.
A scaled value `v` stands for `v * snum / sden` milli-units, rounded to the
nearest integer.
Ties are rounded away from zero if `r` is 0, or to the even integer if `r`
is 1.
Without an explicit scale, both `snum` and `sden` are 1.

Usually `sden` is 1, and `snum` is the greatest common divisor of the
values.
For example, `snum` is 500 for values that are multiples of 0.5 units.

Other values of `sden` are for signal strengths that a receiver measured in
steps such as 1/16 or 1/32 dB, which have no useful common divisor once
they are rounded to three decimals.
For example, `snum / sden` is 125 / 2 for steps of 1/16 dB.
Both tie rules occur in practice.

#### Filter

Differencing noisy values leaves results that are correlated with those
just before them, which the filter removes.
It has four fields: SLEB128 weights `w1`, `w2` and `w3`, each from -4096 to
4096, and a ULEB128 `b` from 0 to 40.
A reader reverses it with

`d[i] = e[i] + floor((w1 * h[i-1] + w2 * h[i-2] + w3 * h[i-3] + 32) / 64)`

where `h[i]` is `d[i]` if its magnitude is less than `2^b`, and otherwise
zero, so that a cycle slip does not disturb the values after it.
`h` is zero before the first coded value.

#### Gaps and unpredicted values

A gap is one or more consecutive absent values.
The gaps are a ULEB128 count (which may be zero), followed by that many
pairs of (a) a ULEB128 count of the values before this gap (and after the
previous one, if any), and (b) a ULEB128 count-minus-1 of the values in the
gap.
The values after the last gap are all present.
A gap MUST NOT extend beyond the last value.

An *unpredicted value* is one that is present where the prediction is not
available.
If the predictor kind is not zero, the unpredicted values are listed as a
ULEB128 count (which may be zero) followed by the scaled values themselves,
in order.
Each is written as the SLEB128 difference from the one before it, or from
zero for the first.
A reader finds out where they belong when it computes the predictions.
The count MUST match the number of such places.

#### Blocks

Each block holds what is specific to a run of consecutive coded values, and
the blocks together cover all the coded values.
Let `u` be the ZigZag form of `e[i]`: `2 * e[i]` if it is not negative, or
`-2 * e[i] - 1` if it is.
The block has a *shift* `s`, and splits `u` into its `s` low bits, which are
in the block, and `v = floor(u / 2^s)`, which has a [token](#tokens).

A block consists of the following, in this order:

1. One byte with its size code in the high 3 bits and the shift in the low
   5 bits.
1. One byte with the number of its token table, from 0 to 31.
1. If the shift is not zero, the low bits, as a bit matrix.
   The matrix has `s` rows, each `ceil(m / 8)` bytes long, for a block of `m`
   values.
   The first row holds the most significant of the `s` bits of each value,
   with the first value in the most significant bit of the first byte.
   Unused bits at the end of each row are zero.
1. For each `v` in the block that is 75 or more, in order, the ULEB128 value
   `v - 75`.

| Size code | Values in block |
| :-------: | :-------------- |
| 0 | 8 |
| 1 | 24 |
| 2 | 56 |
| 3 | 144 |
| 4 | 240 |
| 5 | 640 |
| 6 | 2048 |
| 7 | all that are left, which MUST be at most 2048 |

`u` MUST be less than 2^64.

#### Tokens

Each `v` has one of 19 tokens, and some tokens have *extra bits* to
distinguish the values that share them:

| Token | `v` | Extra bits |
| :---: | :-- | :--------: |
| 0-11 | the same as the token | 0 |
| 12 | 12 | 0 |
| 13 | 13-14 | 1 |
| 14 | 15-18 | 2 |
| 15 | 19-26 | 3 |
| 16 | 27-42 | 4 |
| 17 | 43-74 | 5 |
| 18 | 75 or more, with `v - 75` in the block | 0 |

The extra bits are how much `v` exceeds the least value for its token.

The tokens are coded with tabled asymmetric numeral systems (tANS).
Each of the 32 token tables is a fixed part of the format, given in
[Appendix B](#appendix-b-token-tables).
For each *state* from 0 to 511, a table has a token, a number of state bits
and a base.

The token sequence is a string of bits, in which each number has its least
significant bit first, and which fills each byte starting from the least
significant bit.
It uses several states in turn: `L = 2` if there are fewer than 4096 coded
values, or `L = 4` otherwise.
The bits are:

1. The first values of states 0 to `L - 1`, in order, with 9 bits each.
1. For each coded value `i`, counting from zero:
   1. State `i mod L`, with the table that this value's block selects, gives
      the token.
   1. The token's extra bits, if any, come next.
   1. Then come as many state bits as the table says.
      Their value plus the table's base is the new value of the state.
1. Zero bits up to the end of the last byte.

After the last value, every state MUST be zero, and the sequence MUST end
in the same byte.
This detects many errors in a file without digests.

An encoder works backwards: it starts with every state equal to zero, and
goes from the last coded value to the first.
For each value, the old state is the one (there is exactly one) that has
the right token and from which the state bits can lead to the new state.
The table also has to have the token, because most tables give some tokens
no states.

#### Encoder and reader guidance

Recommended encoding procedure for each satellite:

1. Find each signal's scale from the values that are present.
   This is usually their greatest common divisor.
   If a signal strength has no common divisor, look for a fraction that
   gives every value exactly, such as by trying steps of 1/3 dB, 1/6 dB, 1/7
   dB and so on.
   Values that do not have such steps rule out each candidate quickly.
1. Choose a reference carrier phase for each satellite, typically the
   one present at the most epochs, and code it without a reference.
   For each other observation code, subtract the prediction from the
   scaled value where it is available, and use the predictor only if the
   result is smaller.
   The scale is that of the observation values themselves; rounding the
   prediction to that scale keeps the residuals multiples of it.
   (Some receivers quantize pseudoranges to 2 cm; omitting this rounding
   destroys that common factor.)
1. Suggested predictors, with frequencies in Hz:
   - Carrier phase `L` on band `b` from reference phase on band `a`:
     kind 1 with `num / den = f[b] / f[a]`.
   - Pseudorange `C` or `P` on band `b` from carrier phase `L` on band
     `b` (or the reference phase on band `a`): kind 1 with
     `num / den = 299792458 / f`, where `f` is the frequency of that
     phase.
   - Doppler `D` on band `b` from carrier phase on band `a`: kind 2,
     stencil 1 (central difference), with `num / den = -f[b] / f[a]`.
   - A second or later pseudorange, from an earlier one: kind 1 with
     `num / den = 1`.
   - A second or later Doppler on band `b`, from an earlier one on band
     `a`: kind 1 with `num / den = f[b] / f[a]`.
     This is usually much smaller than prediction from carrier phase.
     The earlier signal must be unpredicted, or predicted from an
     unpredicted signal, to respect the limit on prediction chains.
   - The GPS signal strength `S2W`, from `S1W`: kind 1 with
     `num / den = 1`.
     Many receivers report equal or nearly equal values for the two,
     because they track P(Y) code by combining L1 and L2.
     Writers SHOULD NOT use an SSI reference that is predicted from a
     predicted signal, because some readers do not accept that.
   - The reference phase on band `a`: kind 3 with a clock column of
     carrier phase, and `cnum / cden = f[a] / f`, where `f` is the
     frequency for which the column holds cycles.
     Any Doppler that would use kind 2 can use kind 4 instead, with a
     second column for Doppler.
     See the [`RCLK` chunk](#rclk-chunk).
   - For GLONASS FDMA signals, the frequencies depend on the
     satellite's frequency channel (from the `GLONASS SLOT / FRQ #`
     header record, or estimated from the data).
     The G1/G2 frequency ratio is 9/7 for every channel.
1. Select the delta order, for example by estimating the size of the result
   for each one.
1. To find a filter, fit the weights to the differences by least squares,
   leaving out any that are much larger than the median.
   The best delta order with a filter is often one lower than without.
1. Choose the blocks, with the shift and token table of each.
   Greedy selection is suboptimal, but dynamic programming finds the
   sequence of blocks with the smallest total cost.
   (Working backwards, choose the block size, shift and table that result in
   the shortest coded form; this may be saved to guide the forward encoding
   pass.)
   The cost of a token with `f` of a table's 512 states is about
   `9 - log2(f)` bits.
   The shifts worth trying are those that leave a mean `v` of about 2 to 16.
   `rnx2srnx` uses integers for these costs, so that every build writes the
   same file.

Decoding a chunk with a predictor requires its reference's decoded
values (and, for a two-step chain, that reference's reference).
Encoders SHOULD write a satellite's referenced chunks before the chunks
that use them, so that a sequential reader can decode them in file
order.
Readers that decode one observation code at a time SHOULD cache each
satellite's decoded reference columns (its carrier phases, and often a
pseudorange and a Doppler) and reuse them for that satellite's other
observation codes.
A reader that decodes epoch by epoch needs one satellite epoch of
look-ahead on the reference for central-difference predictors.

Reversing a filter takes one value at a time, because each depends on the
three before it, but the filters of different chunks do not depend on each
other.
A reader that wants several observation codes can reverse their filters in
step, one value of each at a time, which takes little longer than for one of
them.
Predictions do not get in the way of this, because they are added later.

### SATE Chunk

The `SATE` payload lists the observation times and codes for a single
satellite.
It consists of the satellite name with a trailing '\0' byte, SLEB128
file offsets for each observation code's `SOC3`, `SOC2` or `SOCD` chunk
(relative to the start of the `SATE` chunk's FOURCC), and epoch presence
data, in that order.
The number of signals is controlled by the `RHDR` chunk payload.
A zero file offset means that signal never had a value or an indicator.
A reader distinguishes these by the FOURCC at the offset; one satellite MAY
use more than one of them.

A given satellite name MUST be used in at most one `SATE` chunk.

#### Satellite epoch presence

The epoch presence data within a `SATE` chunk is represented as a
ULEB128 count-minus-1 of runs, followed by that many interleaved pairs
of (a) a ULEB128 count of how many epochs the satellite was absent
before this run, and (b) a ULEB128 count-minus-1 of how many
consecutive epochs the satellite was then present.
The absent count MAY be zero (e.g., when the satellite is observed
starting at the first epoch); the present count is at least 1 by
construction.
The runs MUST NOT extend past the last epoch in the epoch chunk.

For example, if this consists of the values `1 2 5 4 6`, the satellite
was observed during two (1+1) spans of epochs:

- six (5+1) epochs starting at the third (2+1) epoch described in the
  epoch chunk, and
- seven (6+1) epochs starting at the 14th epoch (4+1 epochs after the
  last epoch in the first span).

### SDIR Chunk

The `SDIR` payload consists of the file offset of the epoch chunk,
followed by the file offset of the first `EVTF` chunk, followed by a
sequence of satellite directory entries.
If the epoch chunk's file offset is zero, the file has no epoch chunk.
If the `EVTF` file offset is zero, no special events are present.

Each satellite directory entry contains the three-character satellite
identifier as used in RINEX, followed by the file offset of the
satellite's `SATE` chunk.

## Digest Identifiers

### Table of Digest Functions

| Identifier | Length | Description |
| :--------: | :----: | :---------- |
| 0 | 0 | Null digest |
| 2 | 4 | CRC32C |
| 4 | 16 | BLAKE3, 16-byte output |
| 5 | 32 | BLAKE3, 32-byte output |

Other digest values are reserved for future definition.
However, excluding the null digest, the four LSBs of the identifier are
intended to indicate the digest length in bytes:

| LSBs | Length |
| :--: | :----- |
| 0 | 1 |
| 1 | 2 |
| 2 | 4 |
| 3 | 8 |
| 4 | 16 |
| 5 | 32 |
| 6 | 64 |
| 7 | reserved |

### Digest 0: Null digest

The null digest has length zero.

### Digest 2: CRC32C

The CRC32C digest is a 32-bit cyclic redundancy checksum using the
generator polynomial given by G. Castagnoli et al.
A formal definition is given in [RFC 3720](https://tools.ietf.org/html/rfc3720), section 12.1.

### Digest 4: BLAKE3, 16-byte output

### Digest 5: BLAKE3, 32-byte output

The BLAKE3 digest is a cryptographic message digest from the
cryptographic research community.  It uses a compression function
derived from BLAKE2s (and so from the ChaCha permutation) in a Merkle tree,
providing high throughput and parallelism.
A reference implementation and formal definition are available at
[github.com/BLAKE3-team/BLAKE3-specs](https://github.com/BLAKE3-team/BLAKE3-specs).
The `libblake3` library provides a convenient implementation.

The 16-byte and 32-byte output variants are produced by truncating
the first 16 or 32 bytes of the BLAKE3 output keying material.
As BLAKE3 targets 128 bits of security strength, using a longer output
should not provide any better detection of corrupted files.

### Rationale for digest choices

CRC32C is a short but fairly robust digest that is accelerated by
common CPUs, and is suitable as the per-chunk digest.
BLAKE3 is a high-speed cryptographically strong digest function, and
is suitable as the file-level digest; its length amortizes very well.

## Appendix A: Legacy Formats

This appendix describes formats that newer ones replace.
Their descriptions are as binding as the rest of this document: files
that use them remain valid, and readers of major version 2 SHOULD support
them.

### Files marked as version 1.2

`EPO2` was first specified as revision 1.2.
Readers of major version 2 SHOULD accept `EPO2` in a file marked as
version 1.2.
Writers MUST NOT mark new files as version 1.2.

### EPOC Chunk

The `EPOC` payload is exactly like the [`EPO2`](#epo2-chunk) payload except
that it has no list of [restarts](#restarts), and for the units of time:

- A positive interval represents the interval in seconds times 1e7.
  (A negative interval still represents the negated number of seconds.)
- The ULEB128 for the initial time-of-day is hours times 1e11 plus minutes
  times 1e9 plus seconds times 1e7.

There is no limit on how far apart its epochs may be.

A file of major version 2 MUST NOT have an `EPOC` chunk.
An encoder that writes files of major version 1 needs to use major version
2 instead if any epoch has the extra digits of seconds from RINEX 4.02.

### Restarts in EVTF

In a file of major version 1, a record with epoch flag 1 is stored in an
`EVTF` chunk like one with flag 6, and MUST NOT be represented in the epoch
chunk or any chunk of observations.
Some files with an `EPO2` chunk also do this, because they were written
before it had a list of restarts.
Readers SHOULD accept such records in a file of any version, and SHOULD
present them like any other epoch with observations.

An encoder SHOULD write a file of major version 2 if any epoch has flag 1,
unless its epochs are too far apart for an `EPO2` chunk.
A program that moves such a record from `EVTF` to chunks of observations
SHOULD keep any [indicators](#loss-of-lock-indicators) of its blank
observations.

### Drafts of revision 2.0

Files written according to drafts of revision 2.0 may have an
`EPOC` chunk, although their major version is 2, or have `EVTF` chunks
between the epoch chunk and `RCLK`.
Writers MUST NOT write such files, and readers MAY accept them.

Some drafts also had `RHDZ` and `SAT2` chunks, other features of `SOC2`
chunks (more encoding schemas, and predictor kinds 3 and 4), another
format for `RCLK` columns, and other [token tables](#appendix-b-token-tables).
These were never part of a final revision, and are not described here.
A reader that does not support `RHDZ` or `SAT2` SHOULD report an error for a
file that has one, rather than ignore it like other unrecognized chunks,
because the file would seem to have no header or no observations.

### SOC2 Chunk

`SOC2` was added in revision 1.1, and is the usual chunk for observations in
files of major version 1.
Its payload, like that of [`SOC3`](#soc3-chunk), holds the observations for
a single combination of satellite and observation code.
It consists of the following, in this order:

1. The [observation name](#observation-name).
1. A ULEB128 count-minus-1 of observations.
1. [Loss-of-lock indicators](#loss-of-lock-indicators).
1. A ULEB128 mode value, `(s << 2) | k`, where `s` and `k` have the same
   meaning as in the [mode](#mode) of `SOC3`, but `k` MUST be 0, 1 or 2.
   (Readers MAY accept a chunk that is its own SSI reference, which
   `rnx2srnx` wrote before this was disallowed.)
1. [Signal-strength indicators](#ssi-coding).
1. The fields of the [predictor](#predictor), if any.
1. [Packed observation data](#packed-observation-data).

Predictions are rounded twice.
First, the formula for the predictor kind, without any scale, gives a
prediction in milli-units, rounded to the nearest integer.
This is then divided by the scale, and rounded the same way, to give `q[k]`.
Whether a prediction is available also does not depend on the scale.

`SOC2` chunks MAY be used in a file of any revision, including 2.0, and one
satellite MAY have both `SOC2` and `SOC3` chunks.

#### Packed observation data

Packed observation data is represented as delta encoding of scaled
observation data, less any predictions.
Conceptually, the observation data is divided by the scale and the
prediction (if any) is subtracted, then its nth-order deltas are
calculated (for 0 <= `n` < 8), and the deltas are block-encoded.

The packed observation data consists of the following, in this order:

1. A ULEB128 length in bytes of the remaining packed observation data.
1. A ULEB128 encoding schema: the sum of the delta order `n` and either 8
   (if an explicit scale is present) or 0 (otherwise).
1. The scale, if it is explicit.
1. `n` SLEB128 values representing the initial state of the delta decoder.
1. [Blocks](#split-rice-blocks), which together cover the satellite epochs
   in order.

An explicit scale is a ULEB128 indicating the value of the least
significant bit in milli-units (equivalently, the greatest common
denominator of the chunk's observations).
For example, an explicit scale of 500 indicates that observation values
are quantized to half-unit values.
If no explicit scale is used, it is the same as 1: scaled values
directly represent milli-units.
The maximum scale is 1e6 units, represented as one billion in ULEB128.
The scaled values MUST all be integers.

#### Split-Rice blocks

Each block begins with a one-byte header that identifies its type.

| Block Header | Description |
| :----------: | :---------- |
| `000rrrrr` | split-Rice block of 8 values, Rice parameter `r` |
| `001rrrrr` | split-Rice block of 24 values |
| `010rrrrr` | split-Rice block of 56 values |
| `011rrrrr` | split-Rice block of 144 values |
| `100rrrrr` | split-Rice block of 240 values |
| `101rrrrr` | split-Rice block of 640 values |
| `110rrrrr` | split-Rice block of 2048 values |
| `111xxxxx` through `11111010` | reserved |
| `11111011` | delta decoder reset |
| `11111100` | ULEB128 count-minus-1 of unpredicted SLEB128 values |
| `11111101` | ULEB128 count-minus-1 of absent values |
| `11111110` | ULEB128 count-minus-1 of zero values |
| `11111111` | ULEB128 count-minus-1 of SLEB128 values |

Split-Rice, zero-value and SLEB128-value blocks hold last-level deltas.
Through the delta decoder, they yield one value `y` for each present
observation that is not in an unpredicted-values block.
With a nonzero predictor kind, a prediction is available for each of
these, and the observation is `(y + q[k]) * scale`.
With predictor kind 0, the observation is `y * scale`.

An absent-values block (`0xFD`) represents observations that were not
recorded for those epochs (encoded as `INT64_MIN` in the library).
Absent values MUST be excluded from GCD computation and from delta
encoding.
Accordingly, the delta accumulator is not advanced when decoding an
absent-values block; absent values are returned as `INT64_MIN` without
altering the decoder's running state.

A split-Rice block of `m` values with parameter `r` contains:

1. If `r > 0`, a bit matrix of `m` unsigned `r`-bit remainders, in bitwise
   transposed order.
   That is, the most significant bit from each value is stored first, with
   the MSB of the first value in the MSB of the first byte and continuing
   for `m/8` bytes.
   The full matrix is thus `r` rows, each `m/8` bytes long, in big-endian
   bit and byte order, for a total of `r × m/8` bytes.
1. The quotients: for each of the `m` values in order, `q` one bits
   followed by a zero bit, packed most significant bit first, and then
   zero bits up to the next byte boundary.

Each value is `u = q * 2^r + remainder`, which MUST be less than 2^64,
and the last-level delta is `u` decoded as in SLEB128 (ZigZag): `u / 2`
if `u` is even, or `-(u + 1) / 2` if `u` is odd.

The use of this bit matrix representation was inspired by
[Lemire and Boytsov, 2013](https://onlinelibrary.wiley.com/doi/full/10.1002/spe.2203).

A split-Rice block's fixed cost (its header byte and quotient padding)
is small and does not grow with the block's largest value, so long
blocks pay off, especially for 1 Hz data.
These block sizes minimized the total size of a corpus of 1,703 daily
files, mostly 1 Hz, among sets of seven sizes up to 2048.

A delta decoder reset block (`0xFB`) is followed by a ULEB128 new delta
order `n'` (0 through 7) and `n'` SLEB128 values.
The decoder discards its state and continues exactly as at the start of
the packed data with order `n'` and those initial state values.
The scale does not change, and the block itself contains no
observations.

An unpredicted-values block (`0xFC`) holds observations at satellite
epochs where this chunk's prediction is not available.
Each value is the scaled observation itself (the observation divided by
the scale), not a delta.
Like absent values, unpredicted values do not advance the delta decoder.
With a nonzero predictor kind, every present observation at a satellite
epoch without an available prediction MUST be coded in an
unpredicted-values block, and only those observations may be.
With predictor kind 0, unpredicted-values blocks MUST NOT be used.

#### SOC2 encoding guidance

Choose scales, predictors and delta orders as for
[`SOC3`](#encoder-and-reader-guidance), but only with whole-number scales
and predictor kinds 1 and 2.
Dynamic programming also finds the best sequence of split-Rice blocks.
Blocks whose values would need `r > 31`, or a few values that would not
fill an 8-element block (including at the end of the sequence), should
use zero-value (`0xFE`) or SLEB128-value (`0xFF`) blocks instead.

### SOCD Chunk

The `SOCD` payload, like that of [`SOC2`](#soc2-chunk), holds the
observations for a single combination of satellite and observation code.
It consists of the following, in this order:

1. The [observation name](#observation-name).
1. A ULEB128 count-minus-1 of observations.
1. [Loss-of-lock indicators](#loss-of-lock-indicators).
1. Signal-strength indicators, coded as in `SOC2`
   [without an SSI reference](#ssi-coding).
1. [Packed observation data](#packed-observation-data) as in `SOC2` with
   predictor kind 0, except that it uses the blocks below.

There is no mode value, and there are no predictor fields.

`SOCD` chunks MAY be used in a file of any revision, including 2.0.

#### Bit-matrix blocks

Each block begins with one byte that identifies the block packing.

| Block Header | Description |
| :----------: | :---------- |
| `000kkkkk` | 8×`(k+1)` bit matrix |
| `001kkkkk` | 16×`(k+1)` bit matrix |
| `010kkkkk` | 24×`(k+1)` bit matrix |
| `011kkkkk` | 32×`(k+1)` bit matrix |
| `100kkkkk` | 40×`(k+1)` bit matrix |
| `101kkkkk` | 48×`(k+1)` bit matrix |
| `110kkkkk` | 112×`(k+1)` bit matrix |
| `111xxxxx` through `11111100` | reserved |
| `11111101` | ULEB128 count-minus-1 of absent values |
| `11111110` | ULEB128 count-minus-1 of zero values |
| `11111111` | ULEB128 count-minus-1 of SLEB128 values |

Absent-value, zero-value and SLEB128-value blocks have the same meaning
as in `SOC2`.

An `m×(k+1)` bit matrix (where `m` is 8, 16, 24, 32, 40, 48, or 112)
holds `m` last-level deltas, each with `k+1` bits in the file, laid out
like the remainders of a [split-Rice block](#split-rice-blocks): `k+1`
rows, each `m/8` bytes long, for a total of `(k+1) × m/8` bytes.
The `k+1` bits are in two's-complement format, so the first (most
significant) bit is repeated to sign-extend the values.

#### SOCD Encoding Guidance

Encode each signal as for `SOC2` without a predictor.
The variable block sizes (8, 16, 24, 32, 40, 48, 112) allow an encoder to
adapt to local variation in bit-widths, and the same shortest-path search
finds the best sequence of them.
If a region needs more than 32 bits per value, or contains only a few
values that would not fill an 8-element block (including at the end of the
sequence), use zero-value (`0xFE`) or SLEB128-value (`0xFF`) blocks
instead.

## Appendix B: Token Tables

This appendix defines the token tables that [`SOC3`](#tokens) uses.
The following table lists how many of the 512 states each token has, by
table number and token:

| Table | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 | 17 | 18 |
| :---: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: | --: |
| 0 | 489 | 12 | 11 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 1 | 474 | 0 | 1 | 0 | 0 | 7 | 8 | 4 | 3 | 0 | 0 | 1 | 1 | 6 | 0 | 5 | 1 | 1 | 0 |
| 2 | 413 | 12 | 2 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 2 | 4 | 5 | 62 |
| 3 | 396 | 62 | 53 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 4 | 341 | 86 | 85 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 5 | 334 | 9 | 2 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 2 | 4 | 12 | 36 | 64 | 39 |
| 6 | 321 | 91 | 97 | 1 | 2 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 7 | 300 | 154 | 49 | 8 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 8 | 268 | 2 | 1 | 1 | 1 | 2 | 1 | 36 | 32 | 29 | 31 | 12 | 11 | 10 | 33 | 27 | 11 | 3 | 1 |
| 9 | 264 | 143 | 83 | 15 | 6 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 10 | 233 | 97 | 138 | 14 | 24 | 2 | 2 | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 11 | 211 | 154 | 84 | 38 | 14 | 5 | 2 | 1 | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1 |
| 12 | 210 | 148 | 97 | 36 | 16 | 4 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 13 | 182 | 126 | 102 | 42 | 30 | 10 | 6 | 2 | 2 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| 14 | 179 | 130 | 109 | 46 | 32 | 9 | 5 | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 15 | 161 | 124 | 105 | 53 | 38 | 14 | 9 | 3 | 2 | 1 | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 16 | 141 | 120 | 99 | 64 | 44 | 22 | 12 | 5 | 3 | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 17 | 139 | 118 | 96 | 62 | 42 | 22 | 13 | 6 | 3 | 2 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| 18 | 124 | 109 | 93 | 67 | 49 | 29 | 19 | 10 | 6 | 3 | 1 | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 |
| 19 | 113 | 100 | 89 | 66 | 52 | 33 | 23 | 13 | 8 | 4 | 3 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| 20 | 110 | 79 | 77 | 45 | 47 | 26 | 25 | 14 | 15 | 9 | 9 | 6 | 6 | 9 | 11 | 11 | 6 | 3 | 4 |
| 21 | 96 | 87 | 82 | 65 | 57 | 39 | 32 | 20 | 14 | 8 | 5 | 3 | 2 | 1 | 1 | 0 | 0 | 0 | 0 |
| 22 | 85 | 77 | 74 | 61 | 57 | 41 | 36 | 24 | 20 | 12 | 9 | 5 | 4 | 4 | 2 | 1 | 0 | 0 | 0 |
| 23 | 76 | 68 | 69 | 56 | 57 | 40 | 40 | 26 | 25 | 15 | 14 | 8 | 6 | 7 | 4 | 1 | 0 | 0 | 0 |
| 24 | 76 | 68 | 69 | 55 | 56 | 39 | 40 | 25 | 25 | 15 | 13 | 8 | 6 | 7 | 5 | 2 | 1 | 1 | 1 |
| 25 | 65 | 61 | 60 | 53 | 51 | 42 | 39 | 30 | 28 | 20 | 18 | 12 | 10 | 12 | 9 | 2 | 0 | 0 | 0 |
| 26 | 61 | 57 | 57 | 50 | 49 | 40 | 39 | 30 | 29 | 21 | 19 | 13 | 12 | 15 | 13 | 4 | 1 | 1 | 1 |
| 27 | 52 | 47 | 49 | 42 | 46 | 36 | 38 | 28 | 32 | 22 | 24 | 16 | 17 | 23 | 25 | 13 | 2 | 0 | 0 |
| 28 | 49 | 46 | 46 | 41 | 42 | 36 | 36 | 29 | 30 | 23 | 23 | 17 | 17 | 24 | 28 | 18 | 5 | 1 | 1 |
| 29 | 38 | 35 | 36 | 33 | 36 | 30 | 32 | 26 | 30 | 23 | 25 | 18 | 21 | 32 | 45 | 38 | 12 | 1 | 1 |
| 30 | 30 | 28 | 29 | 26 | 28 | 25 | 27 | 22 | 26 | 21 | 23 | 18 | 21 | 34 | 55 | 62 | 32 | 4 | 1 |
| 31 | 22 | 21 | 21 | 19 | 21 | 19 | 20 | 17 | 20 | 17 | 19 | 15 | 18 | 31 | 55 | 80 | 72 | 22 | 3 |

To build a token table from its row:

1. Give each state a token.
   Start at state 0.
   For each token in increasing order, repeat as many times as the token has
   states: give the token to the current state, and move on to the state 323
   later (modulo 512).
   This reaches each state exactly once.
1. Go through the states from 0 to 511.
   For a state whose token has `f` states, let `c` be `f` plus the number of
   earlier states with the same token, so that `c` goes from `f` to
   `2 * f - 1`.
   The state has `9 - floor(log2(c))` state bits, and its base is
   `c` times 2 to the power of that number of bits, minus 512.

For example, table 0 gives state 0 to token 0 because it is the first.
Token 0 has 489 states, so `c` is 489 there; state 0 has one state bit,
because `floor(log2(489))` is 8, and its base is `489 * 2 - 512`, or 466.

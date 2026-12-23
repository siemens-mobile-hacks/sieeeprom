# The stock EEPROM format, and what sieeeprom does with it

Siemens SGOLD and SGOLD2 phones keep their calibration and settings in two flash regions: EELITE
(one partition) and EEFULL (two partitions, one kept free for reclaims). Both use the record layer
and state machine of the stock's flash file system, which the `sieffs` library documents in its
`doc/stock-ffs.md` (cited below as *sieffs F1, W1, B4* and so on). This page lists what the EEPROM
regions add and what sieeeprom does with it. The facts come from:

- Ghidra addresses in the EL71 v45 firmware;
- surveys of fullflash dumps, read only;
- flash traces of the stock firmware in the pmb887x emulator, on copies of fullflashes.

None of it is transcribed code. The fullflashes are not in this repository.

Two layouts exist:

| Layout | Phones checked | Partition | Header | Entries | Data |
|---|---|---|---|---|---|
| `NSG` (ELKA and NSG flash) | EL71, E71, S68, C81, M81 | 256 KiB | last 32 bytes | 32-byte slots, downward | 1 KiB units upward, tails inline in the slots |
| `SG` | S75, SL75, C75, S66 (SGOLD) | 128 KiB | first 16 bytes | 16-byte entries, downward | packed upward from offset 16 |

The SGOLD S65/S66 EEPROM uses the same SG layout as the SGOLD2 non-ELKA phones. The S66 v34 has
EELITE at FE0000 (128 KiB) and EEFULL at 220000 (2 × 128 KiB).

## S: what is on the flash

**S1. Partitions.**
- The stock's FLASH_PARTS table (EL71 A08BA23C, rows of 0x34 bytes, names at A08BA410) types
  EEFULL as 0 and EELITE as 1:
  - Type 0, like the FFS volumes: multi-block, reclaimed through a spare.
  - Type 1: a single block, never reclaimed.
- The EL71's EEFULL table at A0823A68 lists A3F40000 and A3F80000, each 0x40000 bytes.
- The EL71's EELITE table at A0823680 lists A0040000, 0x40000 bytes.
- The NSG header is the partition's last 32 bytes:
  - `name[8]`
  - a u16 counter at +8 (the erase count, see R3)
  - a zero u16 at +10
  - the state word at +12: FFFFFFF0 means formatted, FFFFFFC0 means reclaiming
  - 16 bytes of FF
- The SG header is the first 16 of these bytes, at the start of the partition.
- Source: sieffs F1 and every dump surveyed. The two EEFULL headers' counters differ by 1 on most
  dumps (for example 0xAD/0xAC on an E71, 0x51/0x50 on an S75), but not always: an EL71 v41 image
  has 0 in both.

**S2. Entries and states.**
- Each entry starts with four words: state, id word, size, and +12.
- In the NSG layout +12 is the record's data offset for an external record, or the partition's data
  end at the time of writing for an inline one. In the SG layout it is the data's offset in the
  partition.
- The states are FFFFFFFF free, FFFFFFFC allocated, FFFFFFF0 writing, FFFFFFC0 valid, FFFFFF00
  obsolete.
- The NSG layout puts entries in 32-byte slots, from the partition's end minus 64 downward. The next
  entry goes below the lowest slot the record uses.
- The SG layout puts 16-byte entries from the end minus 16 downward.
- A word between two states rounds to the state of the pair its highest cleared bit is in: a
  program a cut stopped half way reads as the state it was going to (FFFFFF80 reads as FFFFFF00).
  FUN_a0573020 (sieffs W2); the mount writes the rounded word back at A0573640–A0573684.
- A word that is no state at all stops the mount with fatal 0x86 (A0573768).

**S3. Ids.**
- The id word is `aux << 24 | id24`, read at memman_read_eit_entry A07FDED4.
- EEFULL stores the block id less 5000 (block 5436 is stored as 436).
- NSG EELITE stores the block's version in `aux`.

**S4. Sizes.** The geometry struct at A08BA1AC holds three values:
- a unit of 2^10 bytes
- an EELITE inline limit of 2^4 = 16 bytes
- a slot factor of 2 (32-byte slots)

The EEFULL tail threshold is 1024 / 2 = 0x200. From memman_get_aligned_data_size A07FDA1C:

- **EEFULL (type 0).** The bytes in data units are `size` rounded down to KiB, plus one more KiB if
  the remainder is over 0x200. A remainder of 0x200 or less is the inline tail.
- **NSG EELITE (type 1).** Up to 16 bytes are inline only. Over 16 bytes, the size is rounded up to
  whole KiB with no tail.
- **SG** (the geometry pointer is NULL). EELITE aligns to 4 bytes and EEFULL is exact, with no tail.

The space an entry takes comes from memman_get_entry_padding A07FD990 and
memman_get_entry_storage_size A07FDAE4:
- NSG: `2·(pad + 16) + units`, where pad rounds the tail up to 16 bytes.
- SG: the aligned size plus 16.

Check: a walk with these formulas lands exactly on every entry of every NSG dump surveyed: E71,
EL71, S68, C81 and M81, both regions each.

**S5. Where a record's bytes are.** From memman_get_block_data_regions A07FDB80:
- The head (the whole KiB units) is in the data area, at the entry's +12.
- The tail is inline in the slots under the entry.
- The tail is cut into 16-byte runs from the record's **end**. The last 16 bytes sit in the slot
  under the entry, the 16 before them in the slot under that, and so on.
- The lowest run is right-justified in its slot.

**An external record is not one contiguous run from +12.** Reading it that way gives wrong data for
every EEFULL block that has both a head and a tail (on the E71, the blocks of 3309, 16385 and 2334
bytes). `tests/test_sieeeprom.c` builds such a record by hand (`test_external_tail`) and reads it
back.

**S6. Payloads.**
- EEFULL in both layouts: the record's first byte is the block's version.
- NSG EELITE: the version is `aux` (S3).
- SG EELITE: the version is the record's last byte (FUN_a04f1480).

*Extended versions.* A version with bit 7 set (for EEFULL: and not FF) carries metadata. No dump has
one, and where the metadata sits is not established:
- EEFULL: pmb887x-bsp (`unit/eeprom.c`) and sieeeprom both take 6 bytes off the size, the version
  byte included. They disagree on the data's start: the bsp puts it right after the version byte,
  sieeeprom at byte 6.
- EELITE: GetEELiteBlockInfo A04EE8E0 reports `size − 5` and `version − 0x80` when the version is
  0x80 or more. sieeeprom reports that size and takes the data from byte 0.

**Such blocks must not be written.** `sieeeprom_write` and `sieeeprom_plan_write` refuse the version
(`SIEEEPROM_ERR_PARAM`). `sieeeprom_update` and `sieeeprom_plan_update` do **not** check it and
would patch at an unproven offset: before an update, the caller must check that `extended` in the
record `sieeeprom_find` gives is false.

**S7. Data placement.**
- NSG: data units are filled upward from the partition's start. The data end only grows until the
  next reclaim.
- SG EEFULL is byte-packed. SG EELITE records start on 4-byte boundaries, as every SG dump shows.
- On the C75 v24, two SG EEFULL entries point at the same data offset (0x10813). The index order is
  therefore not always the data order. Readers aren't affected.

**S8. Free space is not always erased.** The clean EL71 v45 dump has non-FF bytes in EELITE's free
space (0x2F900–0x3B393, between the data end 0x12000 and the lowest entry 0x3F340). A writer must
check that the bytes it is about to program are erased. The library does, and returns
`SIEEEPROM_ERR_DIRTY` when they aren't.

## W: writing a block

**W1. Order** (sieffs W1; FW89 `doc/hw/eefull-write.md` facts 1–10; this page's traces):
1. The new entry's state goes to FC (allocated).
2. The 16-byte entry is programmed: the state FC again, the id word, the size and +12.
3. The state goes to F0 (being written).
4. The data is programmed. In the NSG layout:
   - each data unit is one buffered program of the whole 1024 bytes (`buffered program 512 words` in
     the trace);
   - the tail runs are programmed one 16-byte slot half at a time, lowest slot first.
5. The state goes to C0 (valid).
6. The old copy's state goes to 00 (obsolete).

A state change is one 2-byte program of the word's low half in the NSG layout, the whole word in
the SG layout (W3). `sieeeprom_apply` follows this order, then reads everything back.

**W2. Placement.** FFS_FindBlockWithSpace A05783FC is called at A0574850. The entry is then
accounted (memman_account_eit_entry at A05748F0) and FFS_RecalculateBlockStatistics A05789C8 runs at
A0574908. If the check fails, the accounting is undone and recalculated (A057493C), and the write
goes to GC (A05755FC; FFS_SelectGcBlock A0578478 is called at A0575608). The write only stops with
fatal 0x91 when even the restored state fails.

The library places a record in the fullest partition that fits. It then runs the same statistics
check with the record accounted (M4). If no partition fits or the check fails, it returns
`SIEEEPROM_ERR_RECLAIM`, or `SIEEEPROM_ERR_NOSPC` when a reclaim couldn't help: EELITE, a single
partition, or no obsolete record to free.

**W3. The SG layout's programs.** Traced on the stock S75 v40 in pmb887x-emu (`--trace 'FLASH*'
--trace-time`, 40 s from power-on, on a copy of its fullflash; FW89 `doc/hw/eefull-write.md` facts
14–17). The S75's chips take buffered programs (0xE8) for everything. Each record is:
1. The entry's state word FFFFFFFC: the whole word, one 4-byte program.
2. The 16-byte entry: FFFFFFFC, id − 5000, size, the data's offset in the partition (the data end).
3. The state word FFFFFFF0.
4. The data, packed at the data end, in pieces that end at the 64-byte write buffers. A record
   starting or ending in the middle of a half-word programs the other byte of that half-word as
   it is: 0x00 at 0x3FDEA0E, the last byte of the record before it, FF where it is erased.
5. FFFFFFC0, then the old copy's FFFFFF00, each a 4-byte program.

The library's SG writer does exactly this. Check: the 15 records the stock wrote in that run (EEFULL
5261, 5335, 5336, 5012, 5168, 5262, 5430, 5278, 5274, 5342, 5015, 5070, 5138, 5039, 5075; the
first four in partition 1, the rest in partition 0 once partition 1 was full), written in the same
order by the library onto the original region, give the stock's 178 programs, address, length and
bytes, and the same region (0 bytes differ). The same run on the Spansion variant
(`siemens-s75+spansion`, the AMD command set) ends with the same EEFULL bytes but for two bytes of
a time stamp inside 5335 and 5336.

The S75 v40's one in-place program in that run (5261's first six bytes, 04 F0 FF 01 00 72 at
0x3FDCF3A, before its new copy) is the case of R5.

**W4. The SGOLD S66** (the stock S66 v34 traced the same way, 40 s): the same layout and the same
entry and state programs, but the data's first byte (the version) is programmed alone first, a
2-byte program of its half-word, then the rest of the record from the next byte on, in the same
64-byte pieces (at an even start the version's half-word is programmed again with the data). 14
records written by the library give the same region (0 bytes differ), but not the same programs: the
library follows the S75 (W3), not the S66.

## R: reclaim (the stock's clean-up)

Traced on an E71 v45 copy (`--trace FLASH*` with times) whose partition 0 the library had filled by
rewriting 5436 +0x12 565 times, until the statistics check refused another write:
- partition 0 had 0x6120 bytes free;
- partition 1 was full (lowest entry at the data end, 0x1F000), with 61 valid records of 0x6120
  bytes.

The stock's first EEFULL write at boot then reclaimed partition 1.

**R1. The victim.** The stock sets the victim's header state to C0 (reclaiming). The victim is not
the partition with the most free space, but the one with dead space and the fewest valid bytes. This
is the library's choice too (`sieeeprom_victim` in src/sieeeprom_check.c).

**R2. The moves.** The stock copies each valid record of the victim, starting from the victim's top
entry and going down. It uses the W1 order with the victim's copy as the old one: the 00 follows
each copy.

**R3. The erase.** Then, in order:
1. The victim's header state word goes to 00000000.
2. The 256 KiB block is erased (0.87 s in the emulator's timing model).
3. A new header is written: state FC, then name and counter, then state F0.

The new counter was 0xAD. The victim's was 0xAC and the other partition's was 0xAD, so "old + 1"
and "the other's" can't be told apart here. The library writes old + 1.

**R4. Check.** The library's `sieeeprom_reclaim`, run on the same filled copy, gives exactly the
bytes of the stock's reclaim. The comparison replays the trace's programs and erase up to the new
header onto the copy and compares the whole EEFULL region: 0 bytes differ.

After the reclaim, the stock went on writing blocks into the fresh partition, because partition 0
was then exactly full. The region checked clean after the emulator stopped.

**R5. In-place programs are out of scope.** In the same run the stock programmed a byte inside a
valid record in place: EEFULL 5261, data byte 0, FF to F0. It wrote a new copy of the block 40 ms
later. The library never programs inside a valid record.

**R6. EELITE** is type 1 (S1) and is never reclaimed. When it is full, the library's writes return
`SIEEEPROM_ERR_NOSPC`.

## M: what a power cut leaves, and the mount

These are the stock mount's rules, from FFS_ScanAndMountPartition A0573218 (sieffs W2, W4–W6, B4).
Each "fatal" is a phone that does not boot.

**M1. Mount order and duplicates.**
- The first pass skips a partition that is being reclaimed (A05735F4); it is scanned last. Two
  reclaiming partitions are fatal 0xb0.
- When an id is found again in another partition or lower in the same one (A05737A4), the copy found
  later is programmed FFFFFF00. **The copy kept is the first in mount order**: the reclaiming
  partition last, entries top-down. The library's `sieeeprom_find` takes the same copy.
- A second duplicate in one mount is fatal 0xb2. A duplicate while a partition is reclaiming is
  fatal 0xb3.
- A later copy inside the reclaiming partition is not counted as a duplicate: it is the old copy of
  a finished move, and it is made obsolete.

**M2. Pending entries** (FC or F0) left by a cut:
- With no reclaim under way, the stock deletes the entry (sieffs W2). One at FC is filled with
  zeros (FFFFFFFC, id 0, size 0, offset 0), then goes to FFFFFF3C and FFFFFF00. One at F0 goes to
  FFFFFF30 and FFFFFF00.
- A pending entry with any entry under it in its partition is fatal 0xb1.
- A pending entry in the reclaiming partition is fatal 0xb4.

**M3. The interrupted move** (A0573B48–A0573F8C): while a partition is being reclaimed, the entry
left at FC or F0 is taken as the copy of the first valid record in the reclaiming partition, and the
mount finishes it in place. Two records of different sizes are fatal 0xa4. A data unit can be
programmed only once, so before the units are copied on the NSG layout's flash the mount calls
FUN_a05727fc (call at A0573E80). That routine copies the destination's 256 KiB block to the scratch
block 0x3F00000, erases the destination and writes it back without the unfinished data.

**M4. The last check.** FFS_RecalculateBlockStatistics must pass, or the mount stops with fatal 0x97
(sieffs W6): the partition with the most room must be able to take the valid records of the one a
reclaim would take next. It applies to EEFULL when no partition is being reclaimed.

### What sieeeprom_check reports

`sieeeprom_check` reports `SIEEEPROM_ERR_CORRUPT` where the stock would stop, and
`SIEEEPROM_ERR_REPAIR` where it would change something.

One stop is missed: for an interrupted move whose sizes differ (0xa4, M3) it returns
`SIEEEPROM_ERR_REPAIR`. `sieeeprom_repair` then refuses that move with `SIEEEPROM_ERR_CORRUPT`.

### What sieeeprom_repair does

It makes the stock's changes, in this order:
1. It writes the rounded states back.
2. It obsoletes the later duplicate.
3. It clears pending entries. While a partition is being reclaimed it finishes the interrupted
   move instead (M3), without the stock's scratch block, which is outside the region:
   - data units that already read right are kept, erased ones are programmed;
   - with a torn unit the entry is deleted (states 30, 00) and the record is copied again below it.
     When what is left to move no longer fits then, `sieeeprom_repair` returns
     `SIEEEPROM_ERR_NOSPC` and leaves the move as it was: every block still reads.
4. It finishes a reclaim. **This erases** the reclaimed partition.
5. It formats an EEFULL partition left without a header. **This erases the partition, whatever it
   holds.**

Step 5 covers a cut between R3's header 00 and the new F0. The stock's mount formats such a
partition with the counter half way between the lowest and the highest formatted one (sieffs W2,
`FFS_FormatBlockHeader`), and so does the library. Neither looks at the records: a partition whose
header was damaged in some other way loses its blocks too.

Steps 4 and 5 need the `erase` callback. Without it, the function returns `SIEEEPROM_ERR_REPAIR`
after the earlier steps have been programmed.

### Power-cut tests

The tests (`make test`) cut the power at every program and erase of:
- an update, in both layouts;
- a write that needs data units;
- EELITE writes in both layouts;
- NSG reclaims with inline records and with data units, and there also at every operation of the
  repair that follows.

After every cut:
- the stock's mount would not stop, as `sieeeprom_check` models it;
- the block reads as either its old or its new value;
- `sieeeprom_repair` leaves a region that checks clean, with the same value;
- a write then succeeds.

An SG reclaim is tested without power cuts only.

## Survey

`build/sieeeprom check` finds nothing to repair in 425 EELITE and EEFULL regions of real fullflash
dumps, in both layouts and of both kinds.

`make test-dumps` reads every valid block of the regions you list. For a two-partition EEFULL it
then rewrites one block of an in-memory copy until reclaims happen, and checks that every other
block still reads the same. This passes for the E71, EL71, S68, C81, M81, S75, SL75, C75 and S66.

## Proposed Ghidra names (EL71 v45)

Suggested names for functions this page relies on that have none in the /EL71 program:

| Address | Proposed name | Why |
|---|---|---|
| FUN_a04f0b94 | `memman_open_partition` | takes a FLASH_PARTS name and a mode, opens the partition (S1) |
| FUN_a04f1480 | `memman_eelite_block_info` | an EELITE block's size and version; for SG the version is the last byte (S6) |
| FUN_a04ee808 | `eelite_block_info_dispatch` | GetEELiteBlockInfo's source of size and version, by driver mode |
| FUN_a0573020 | `FFS_RoundState` | rounds a state word to the state of its pair (S2) |
| FUN_a05727fc | `FFS_RewriteBlockWithoutRange` | saves the block to 0x3F00000, erases it and writes it back without a range (M3) |

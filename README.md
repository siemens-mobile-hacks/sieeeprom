# sieeeprom

Reads and writes the EELITE and EEFULL regions of Siemens SGOLD and SGOLD2 phones: EL71, E71, S68,
C81 and M81 (the NSG layout), and S75, SL75, C75 and S66 (the SG layout). Blocks written by
sieeeprom look exactly like the stock's own. The format and the stock's rules are in
[doc/format.md](doc/format.md).

**These regions hold the phone's own calibration, which can't be recreated if it is lost.** Keep a
backup of the fullflash before writing to a phone, and read [Before you write](#before-you-write).

- C17, MIT. The API is in `include/sieeeprom.h`.
- No operating system, no allocation, no static state. The caller gives the flash (read, program,
  erase, and an optional memory map) and all memory, including a 1 KiB work buffer for writes.
- Reading (`src/sieeeprom.c`) is self-contained, with no libc calls, so it can run where nothing
  else is available. Writing is split into a plan and an apply step, so a caller can open its flash
  write guard for the plan's ranges only.

## Reading

- `sieeeprom_open` detects the layout and the partitions.
- `sieeeprom_find` finds a block by id; EEFULL ids are 5000 and up.
- `sieeeprom_read` gives a block's data and handles every record form, including external blocks
  whose tail lives inline under the entry.
- `sieeeprom_flat` gives a pointer when the data is one run in mapped flash.
- `sieeeprom_walk` lists every entry.
- `sieeeprom_check` tells whether the stock's mount would accept the region as it is, repair it, or
  stop.

## Writing

The stock's order, power-cut safe at every step:
1. allocated
2. the fields
3. being written
4. the data
5. valid
6. the old copy obsolete

| Function | What it does | Erases |
|---|---|---|
| `sieeeprom_plan_write`, `sieeeprom_plan_update` | say where everything goes: the entry, the data range and the old copy's state word | no |
| `sieeeprom_apply` | programs the plan and reads it back | no |
| `sieeeprom_delete` | makes a block's valid copy obsolete | no |
| `sieeeprom_reclaim` | the stock's clean-up of a full EEFULL partition | **yes** |
| `sieeeprom_repair` | resolves what a power cut left, the way the stock's mount does | **yes**, to finish a reclaim or format an EEFULL partition without a valid header |
| `sieeeprom_write`, `sieeeprom_update` | plan and apply, with a reclaim when `allow_reclaim` is set and one is needed | **only** through that reclaim |
| `sieeeprom_format` | writes empty partitions | **yes**, everything, when the flash has an `erase` callback |

### Before you write

- **Leave `erase` NULL if nothing may be erased.** The library then never erases, and a write that
  needs a reclaim returns `SIEEEPROM_ERR_RECLAIM`.
- **`sieeeprom_repair` erases an EEFULL partition that has no valid header, whatever it holds.** The
  stock's mount does the same. Look at the region first if a header may be damaged.
- **Don't update a block whose record has `extended` set** (a version with bit 7). `sieeeprom_write`
  refuses such versions, but `sieeeprom_update` doesn't check
  ([doc/format.md](doc/format.md), S6).
- **The ranges a plan programs,** for a write guard:

  | Range | NSG layout | SG layout |
  |---|---|---|
  | Entry (and inline tail) | `fit_lo` to `entry` + 32 | `entry`, 16 bytes |
  | Data | `head_off`, `head_units` bytes | `head_off`, `head_len` bytes, **widened to even offsets at both ends** (the neighbour byte is programmed as it is) |
  | Old copy's state, unless `old_entry` is `SIEEEPROM_NO_ENTRY` | `old_entry`, 2 bytes | `old_entry`, 4 bytes |

## Building and testing

```
make test         # synthetic partitions, power cuts at every operation (sanitizers);
                  # also checks that the read path links nothing, and builds for the ARM926
                  # when arm-none-eabi-gcc is installed
SIEEEPROM_DUMPS="E71.bin@3f40000@80000@full,S75.bin@40000@20000@lite" make test-dumps
make build/sieeeprom
```

`make test-dumps` reads the regions of your fullflashes into memory and never writes the files.

## The tool

```
build/sieeeprom list    FULLFLASH A3F40000 80000 full
build/sieeeprom get     FULLFLASH A3F40000 80000 full 5436 [--raw]
build/sieeeprom check   FULLFLASH A0040000 40000 lite
build/sieeeprom update  FULLFLASH A3F40000 80000 full 5436 0x12 3412 --out COPY [--reclaim]
build/sieeeprom write   FULLFLASH A3F40000 80000 full ID VERSION HEX --out COPY [--reclaim]
build/sieeeprom repair  FULLFLASH A3F40000 80000 full --out COPY
build/sieeeprom reclaim FULLFLASH A3F40000 80000 full --out COPY
```

- The offset and the size are hex; an address from A0000000 is taken as its offset in the file.
- The commands that change a region write a copy, never the file itself.
- Without `--reclaim`, a write or update that needs a reclaim fails.
- `check` exits 0 when the stock's mount would find nothing to do, 3 when it would repair something
  and 4 when it would stop. A command that wrote a copy checks it and exits the same way.

No fullflash is in this repository.

# sieeeprom

Reads and writes the EELITE and EEFULL regions of Siemens SGOLD and SGOLD2 phones: EL71, E71, S68,
C81 and M81 (the NSG layout), and S75, SL75, C75 and S66 (the SG layout). Blocks written by
sieeeprom look exactly like the stock's own. The format and the stock's rules are in
[doc/format.md](doc/format.md).

- C17, MIT. The API is in `include/sieeeprom.h`.
- No operating system, no allocation, no static state. The caller gives the flash (read, program,
  erase, and an optional memory map) and all memory, including a 1 KiB work buffer for writes.
- Reading (`src/sieeeprom.c`) is self-contained, with no libc calls, so it can run where nothing
  else is available. Writing is split into a plan and an apply step, so a caller can open its flash
  write guard for exactly the plan's ranges.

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

- `sieeeprom_plan_write` and `sieeeprom_plan_update` say where everything goes: the entry, the data
  range and the old copy's state word.
- `sieeeprom_apply` programs the plan and reads it back.
- `sieeeprom_reclaim` is the stock's clean-up of a full EEFULL partition. It erases.
- `sieeeprom_repair` resolves what a power cut left, the way the stock's mount does.
- `sieeeprom_write` and `sieeeprom_update` combine these steps.
- `sieeeprom_format` writes empty partitions.

## Building and testing

```
make test         # synthetic partitions, power cuts at every operation (sanitizers);
                  # also checks that the read path links nothing and builds for the ARM926
SIEEEPROM_DUMPS="E71.bin@3f40000@80000@full,S75.bin@40000@20000@lite" make test-dumps
make build/sieeeprom
```

`make test-dumps` reads the regions of your fullflashes into memory and never writes the files.

## The tool

```
build/sieeeprom list   FULLFLASH A3F40000 80000 full
build/sieeeprom get    FULLFLASH A3F40000 80000 full 5436 [--raw]
build/sieeeprom check  FULLFLASH A0040000 40000 lite
build/sieeeprom update FULLFLASH A3F40000 80000 full 5436 0x12 3412 --out COPY
build/sieeeprom write|repair|reclaim ... --out COPY
```

The commands that change a region write a copy, never the file itself. No fullflash is in this
repository.

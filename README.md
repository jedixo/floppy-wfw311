# FLOPPY.386: 32-bit floppy disk driver for Windows for Workgroups 3.11

A VxD that drives the PC floppy disk controller (NEC 765 / Intel 82077 compatible: ports 3F0h-3F7h, IRQ 6, DMA channel 2) in protected mode. Under Windows, floppy access then no longer runs the BIOS's floppy code in V86 mode, and VDMAD no longer copies each transfer through its buffer.

- **MS-DOS programs:** V86 INT 13h / INT 40h for drives 00h/01h are served by the driver (read, write, verify, format, reset, status, disk change). DIR, COPY, FORMAT and DISKCOPY in MS-DOS windows use it.
- **Media:** the data rate is found with READ ID, the geometry from the boot sector. Disk changes are detected through the change line.
- **BlockDev:** the drives are registered with BlockDev, with a media-change function after the descriptor. [FAT32.386](https://github.com/jedixo/fat32-wfw311) uses it to serve A: and B: with 32-bit file access (FAT12).

Setup: copy `bin/FLOPPY.386` to `WINDOWS\SYSTEM` and add `device=floppy.386` to the `[386Enh]` section of SYSTEM.INI. Details, options and test notes: [README.TXT](README.TXT).

Status: early. Tested in QEMU (SeaBIOS, 1.44 MB drive) with WfW 3.11 on MS-DOS 7.1, not on real hardware.

Build: `build.sh` (Git Bash; Open Watcom v2 in `WATCOM_DIR`, NASM in `NASM_DIR`).

License: MIT.

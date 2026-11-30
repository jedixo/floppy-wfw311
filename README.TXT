FLOPPY.386 - 32-bit floppy disk driver for Windows for Workgroups 3.11
=======================================================================

Without it every floppy access under Windows runs the BIOS's floppy code in V86
mode, and VDMAD copies each transfer through its own DMA buffer. FLOPPY.386 drives
the floppy disk controller itself, in protected mode. A VxD in C (Open Watcom v2) and NASM.

What it does
- Controller: NEC 765 / Intel 82077 compatible at 3F0h-3F7h, IRQ 6 (virtualized
  through VPICD: VMs no longer see it), DMA channel 2 through a 32 KB buffer below
  16 MB that does not cross a 64 KB boundary. Drives from CMOS (type per drive) and
  the BIOS equipment word: 360K, 1.2M, 720K, 1.44M, 2.88M.
- The medium: its data rate is found with READ ID at each rate the drive type allows
  (1.44M drive: 500 then 250 kb/s; 2.88M: 1M, 500, 250; 1.2M: 500, 300 with double
  stepping for 360K disks, 250), its geometry from the boot sector's BPB.
- Disk changes: the change line is read before each operation. A change is counted
  (FAT32.386 reads the volume again) and reported once to MS-DOS as status 06h, as the
  BIOS does; a seek then tells whether a disk is in at all. An empty drive keeps its
  line set: only a disk taken out or put in counts, not every look at it.
- Waiting: once Windows runs (Init_Complete), the motor's spin-up, seeks, head settle
  and transfers block the calling VM (Wait_Semaphore with Block_Svc_Ints: its
  interrupts, the mouse and the keyboard, are still serviced, and other VMs run) instead
  of spinning in ring 0. IRQ 6 and a time-out schedule a global event that wakes the
  waiter. A lock keeps one operation at a time (MS-DOS windows, the file system).
  During Device_Init the waits poll.
- Track cache: a read fetches its whole track (one command) into one of 4 track
  buffers, and later reads of that track come from memory, so the file system's
  sector-by-sector FAT and directory reads do not wait a rotation each. Writes through
  the driver update the cached copy; a disk change, a format and any write from MS-DOS
  make the cache stale (they bump the change count it is tagged with). A track with a
  bad sector is read sector by sector, as before.
- Motors go off two seconds after the last operation (a VMM time-out).
- V86 INT 13h and INT 40h for drives 00h/01h are served here: 00h reset, 01h status,
  02h read, 03h write, 04h verify, 05h format track, 16h disk change, 17h/18h medium
  type for formatting (18h returns ES:DI = a diskette parameter table, kept in global
  V86 memory from Sys_Critical_Init: 360K/720K, 1.2M, 1.44M, 2.88M, DMF). 08h and 15h
  do not touch the controller and still reach the BIOS. (The BIOS's own 18h code can
  wait for IRQ 6, which no longer reaches it: FORMAT said "Parameters not supported".) A hard disk reset that reaches the floppy BIOS
  through INT 40h resets the controller here. So MS-DOS, FORMAT, DISKCOPY and every
  program using INT 13h work with A: and B: while the driver owns the controller.
- BlockDev: each drive is registered (writeable, removable, not an INT 13h "FastDisk"
  drive) with read, write and verify. After the descriptor (+70h) come 'FLPY', a
  cdecl function u32 media(bdd) (bit 31: a disk is in; bits 0-30: changes seen, also
  counted for writes and formats from MS-DOS) and the unit. FAT32.386 uses them to
  serve A: and B: in 32-bit code (32-bit file access for floppies: FAT12).
- At Windows' exit: motors off, and the BIOS data area set so the BIOS recalibrates
  and finds the medium again (40:3E, 40:3F, 40:40, 40:41, 40:90-91).
- Status: PM/V86 API (INT 2Fh AX=1684h BX=3F34h): AX=0 version (0100h), AX=1 status
  block (struct fstat in floppy.c) to ES:DI, CX bytes at most.

SYSTEM.INI
  [386Enh] device=floppy.386
  [FLOPPY] SpinUp=500   ms to wait for the motor before a transfer (default 500)
           Debug=1      log to the debug port E9h (QEMU -debugcon)

Limits (this version)
- One controller (3F0h), drives 0 and 1.
- If IRQ 6 is already virtualized by another VxD, or no DMA buffer can be had, the
  driver does not load and the BIOS keeps the floppy drives.

Tested (QEMU 9, SeaBIOS, 1.44M drive, WfW 3.11 on MS-DOS 7.1, with FAT32.386):
- MS-DOS window under Windows, through INT 13h (FAT32.386 without floppy support):
  14 files (1 byte to 300 KB, 1.1 MB) copied from A: and two written back, all
  identical.
- Through FAT32.386 (32-bit file access on A:): the same copies, MD, a copy into the
  subdirectory, DEL, REN; FC identical; CHKDSK A: in MS-DOS afterwards: no errors.
  Disk swapped under Windows (QEMU change): the new disk's files at the next access;
  after Windows' exit MS-DOS lists the new disk. No disk: "Not ready reading drive A,
  Abort, Retry, Fail?", Retry after inserting one lists it. Write-protected disk:
  "Write protect error", the disk unchanged. FORMAT A: /F:720 /V:TEST720 on a blank
  disk in an MS-DOS window: formatted, serial number and label set, a file copied to
  it (2-sector clusters). Windows started twice in one MS-DOS session.
- Two drives (A: and B:, both mounted through FAT32.386): DIR, COPY and FC on B:;
  DISKCOPY A: B: under Windows: the two disks then differ only in the serial number
  DISKCOPY gives the copy, and B: shows the new contents at once.
- Windows started with no disk, and with an unformatted disk, in A:.
- The same batch takes the same time with the blocking waits and the cache (QEMU has
  no rotational delay, so the cache's gain shows on real drives).

Build: build.sh (Open Watcom v2 in WATCOM_DIR, default C:\WATCOM; NASM 2.16 in NASM_DIR or on PATH) -> FLOPPY.386;
fixle.py marks the LE file for the Windows 3.1 VMM loader.

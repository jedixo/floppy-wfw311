/* floppy.c - FLOPPY.386: a 32-bit floppy disk driver for Windows for Workgroups 3.11.

   Without it every floppy access under Windows runs the BIOS's floppy code in V86 mode,
   with VDMAD copying each transfer through its DMA buffer. FLOPPY.386 drives the floppy
   disk controller (NEC 765 / Intel 82077 compatible, ports 3F0h-3F7h, IRQ 6, DMA
   channel 2) itself, in protected mode:
   - V86 INT 13h and INT 40h calls for drives 00h/01h (read, write, verify, format,
     reset, status, disk change) are served here; 08h, 15h, 17h and 18h (no controller
     access) still reach the BIOS, 17h/18h after their medium type is noted for format.
   - Each drive is registered with BlockDev (not as an INT 13h drive), so FAT32.386 can
     mount A: and B: in 32-bit code. A function in the descriptor tells it about disk
     changes (see struct fbdd).
   Transfers go through a 32 KB DMA buffer below 16 MB that does not cross 64 KB.
   The medium is found by its data rate (READ ID at each rate the drive type allows) and
   its geometry by the boot sector's BPB. The disk change line is read before each
   operation; a change is counted (FAT32.386) and reported once to MS-DOS (status 06h).
   Waits (the motor, seeks, transfers) block the calling VM once Windows runs (its
   interrupts are still serviced, other VMs run); a lock keeps one operation at a time.
   Whole tracks are read into a small cache (see tc_read). */

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned long u32;

/* ---- services (flopent.asm) ---- */
extern u32 __cdecl vmm_ms(void);
extern u32 __cdecl vmm_timeout(u32 ms);
extern void __cdecl vmm_cancel_timeout(u32 h);
extern u32 __cdecl vmm_hook_v86(u32 intno);
extern u32 __cdecl vmm_page_alloc(u32 npages, u32 alignmask, u32 maxphyspage, u32 flags, u32 *phys);
extern u32 __cdecl vpicd_virtualize(void *vid);
extern void __cdecl vpicd_eoi(u32 h);
extern void __cdecl vpicd_unmask(u32 h);
extern u32 __cdecl bd_register(void *bdd);
extern const char *__cdecl vmm_profile_string(const char *section, const char *key);
extern void __cdecl dbg_out(int c);
extern u32 __cdecl vmm_gvda(u32 nbytes, u32 flags);
extern void __cdecl vmm_sched_event(void);
extern u32 __cdecl vmm_timeout_wake(u32 ms);
extern u32 __cdecl vmm_sem_create(u32 count);
extern void __cdecl vmm_sem_wait(u32 h);
extern void __cdecl vmm_sem_signal(u32 h);
extern void __cdecl thk_irq(void);
extern void __cdecl thk_bdcmd(void);
extern void __cdecl thk_bdsync(void);

u8 inb(u16 port);
#pragma aux inb = "in al, dx" parm [dx] value [al] modify exact [al];
void outb(u16 port, u8 v);
#pragma aux outb = "out dx, al" parm [dx] [al] modify exact [];
u32 cli_save(void);
#pragma aux cli_save = "pushfd" "pop eax" "cli" value [eax] modify exact [eax];
void flags_restore(u32 f);
#pragma aux flags_restore = "push eax" "popfd" parm [eax] modify exact [];
void sti(void);
#pragma aux sti = "sti" modify exact [];

static void *mset(void *d, int c, u32 n) { u8 *p = d; while (n--) *p++ = (u8)c; return d; }
static void *mcpy(void *d, const void *s, u32 n) { u8 *p = d; const u8 *q = s; while (n--) *p++ = *q++; return d; }

/* ---- debug log (QEMU debug console, port E9h), [FLOPPY] Debug=1 ---- */
static int dbg;
static void putsd(const char *s) { while (*s) dbg_out(*s++); }
static void puthex(u32 v, int n) { while (n--) dbg_out("0123456789ABCDEF"[(v >> (n * 4)) & 15]); }
static void logf(const char *f, u32 a, u32 b, u32 c)
{
    u32 args[3];
    int k = 0;
    if (!dbg) return;
    args[0] = a; args[1] = b; args[2] = c;
    for (; *f; f++) {
        if (*f == '%' && f[1] == 'x') { puthex(args[k++ % 3], 8); f++; }
        else if (*f == '%' && f[1] == 's') { putsd((const char *)args[k++ % 3]); f++; }
        else dbg_out(*f);
    }
}

/* ---- controller ---- */
#define DOR 0x3F2               /* digital output: drive select, /reset, DMA+IRQ, motors */
#define MSR 0x3F4               /* main status: RQM 80h, DIO 40h, busy 10h */
#define FIFO 0x3F5
#define DIR 0x3F7               /* digital input: disk change 80h */
#define CCR 0x3F7               /* configuration control: data rate */
#define R500 0
#define R300 1
#define R250 2
#define R1M 3
#define UNKNOWN 0xFF

struct drive {
    u8 type;                    /* CMOS: 1 360K, 2 1.2M, 3 720K, 4 1.44M, 5/6 2.88M; 0 none */
    u8 rate;                    /* data rate of the medium (CCR value), UNKNOWN */
    u8 dstep;                   /* 40-track medium in an 80-track drive */
    u8 recal;                   /* head position unknown */
    u8 cyl;                     /* physical cylinder under the heads */
    u8 present;                 /* a disk is in (last look) */
    u8 dosflag;                 /* change not yet reported to MS-DOS (INT 13h 06h) */
    u8 fmtrate, fmtdstep, fmtset;   /* INT 13h 17h/18h: the medium to format */
    u16 spt, heads, cyls;       /* geometry (spt 0: not known) */
    u32 total;                  /* sectors */
    u32 gen;                    /* disk changes seen (and writes from MS-DOS) */
};
static struct drive drv[2];
static int ndrv;
static u8 dor;                  /* DOR as last written */
static u32 motor_t[2];          /* when each motor was switched on, 0 = off */
static u32 tmo;                 /* motor-off time-out */
static volatile u32 irqf;
static u32 irqh;
static u8 *dmabuf;
static u32 dmaphys;
static u8 *bda;                 /* BIOS data area (40:0), through the System VM */
static u8 res[7];
static int nres;
static int busy;
static u32 spinup;              /* ms, [FLOPPY] SpinUp= */
static u8 laststat;
#define DMABUF 32768UL

/* the status block (PM/V86 API function 1) */
struct fstat {
    u16 ver, size;
    u8 ndrv, irqok, rsv[2];
    u32 v86calls, bdcalls, sectors, errors, resets, cachehits;
    struct { u8 type, rate, present, spt, heads, cyls, rsv[2]; u32 total, gen; } d[2];
};
static struct fstat st;

/* ---- waiting: polled during Device_Init, then blocking ----
   The IRQ and a time-out schedule a global event, the event signals wsem; the waiter
   blocks on wsem until its condition holds or the time is up (extra signals only make
   it look again). lsem: one operation at a time (VMs and the file system). */
static int canblock;
static u32 wsem, lsem;
static volatile u32 wtmo;
void __cdecl fl_event(void) { if (wsem) vmm_sem_signal(wsem); }
void __cdecl fl_wake(void) { wtmo = 0; vmm_sched_event(); }

static void wait_until(volatile u32 *flag, u32 ms)
{
    u32 t0 = vmm_ms(), f;
    if (!canblock) {
        sti();
        while ((!flag || !*flag) && vmm_ms() - t0 < ms) ;
        return;
    }
    f = cli_save();
    wtmo = vmm_timeout_wake(ms + 1);
    flags_restore(f);
    while ((!flag || !*flag) && vmm_ms() - t0 < ms) vmm_sem_wait(wsem);
    f = cli_save();
    if (wtmo) { vmm_cancel_timeout(wtmo); wtmo = 0; }
    flags_restore(f);
}

static int wait_irq(u32 ms)
{
    wait_until(&irqf, ms);
    if (!irqf) return -1;
    irqf = 0;
    return 0;
}

static void sleep_ms(u32 ms) { wait_until(0, ms); }

/* busy wait: port 61h bit 4 toggles every 15.085 us (refresh); Get_System_Time as a bound */
static void udelay(u32 us)
{
    u32 n = us / 15 + 1, t0 = vmm_ms(), lim = us / 1000 + 60;
    u8 last = (u8)(inb(0x61) & 0x10);
    while (n) {
        u8 x = (u8)(inb(0x61) & 0x10);
        if (x != last) { last = x; n--; }
        else if (vmm_ms() - t0 > lim) break;
    }
}

static int fdc_out(u8 b)
{
    u32 t0 = vmm_ms();
    for (;;) {
        u8 m = inb(MSR);
        if ((m & 0xC0) == 0x80) { outb(FIFO, b); return 0; }
        if (vmm_ms() - t0 > 200) { logf("floppy: controller not ready for a command byte (MSR %x)\r\n", m, 0, 0); return -1; }
    }
}

/* result phase: up to 7 bytes into res[] */
static int results(void)
{
    u32 t0 = vmm_ms();
    nres = 0;
    while (nres < 7) {
        u8 m = inb(MSR);
        if ((m & 0xC0) == 0xC0) { res[nres++] = inb(FIFO); t0 = vmm_ms(); continue; }
        if ((m & 0xC0) == 0x80 && !(m & 0x10)) break;    /* ready for a command: done */
        if (vmm_ms() - t0 > 200) break;
    }
    return nres;
}

static int sense_int(void)
{
    if (fdc_out(0x08)) return -1;
    return results() == 2 ? 0 : -1;
}

static void dor_write(void) { outb(DOR, dor); }

static int fdc_reset(void)
{
    int i, r;
    st.resets++;
    irqf = 0;
    outb(DOR, (u8)(dor & ~0x04));
    udelay(20);
    dor |= 0x0C;
    dor_write();
    r = wait_irq(1000);
    for (i = 0; i < 4; i++) sense_int();
    /* SPECIFY: step rate 3 ms, head unload 240 ms (at 500 kb/s); head load 4 ms, DMA */
    fdc_out(0x03); fdc_out(0xDF); fdc_out(0x02);
    for (i = 0; i < ndrv; i++) drv[i].recal = 1;
    if (r) logf("floppy: no interrupt after controller reset\r\n", 0, 0, 0);
    return r;
}

/* the BIOS was at the controller (INT 13h 17h/18h passed on): its motor time-out off,
   our idea of the motors kept */
static void bios_check(void)
{
    if (bda[0x40] || (bda[0x3F] & 0x0F)) {
        bda[0x40] = 0;
        bda[0x3F] = 0;
        dor_write();
    }
}

static void motor_on(int d)
{
    u8 want = (u8)((dor & 0xF0) | 0x0C | (0x10 << d) | d);
    if (!(dor & (0x10 << d))) motor_t[d] = vmm_ms() | 1;
    dor = want;
    dor_write();
}

static void spin(int d)
{
    u32 on = vmm_ms() - motor_t[d];
    if (on < spinup) sleep_ms(spinup - on);
}

/* time-out: motors off two seconds after the last operation */
void __cdecl fl_motor_off(void)
{
    tmo = 0;
    if (busy) { tmo = vmm_timeout(500); return; }
    dor &= 0x0F;
    dor_write();
    motor_t[0] = motor_t[1] = 0;
}

static void motor_later(void)
{
    u32 f = cli_save();
    if (tmo) vmm_cancel_timeout(tmo);
    tmo = vmm_timeout(2000);
    flags_restore(f);
}

static int recal(int d)
{
    int k;
    for (k = 0; k < 2; k++) {
        irqf = 0;
        if (fdc_out(0x07) || fdc_out((u8)d)) return -1;
        if (wait_irq(3000)) { fdc_reset(); continue; }
        if (sense_int()) continue;
        if ((res[0] & 0xF0) == 0x20 && res[1] == 0) { drv[d].cyl = 0; drv[d].recal = 0; return 0; }
    }
    drv[d].recal = 1;
    return -1;
}

static int seek_phys(int d, int pc)
{
    if (drv[d].recal && recal(d)) return -1;
    if (drv[d].cyl == pc) return 0;
    irqf = 0;
    if (fdc_out(0x0F) || fdc_out((u8)d) || fdc_out((u8)pc)) return -1;
    if (wait_irq(3000)) { fdc_reset(); return -1; }
    if (sense_int() || (res[0] & 0xE0) != 0x20 || res[1] != pc) { drv[d].recal = 1; return -1; }
    drv[d].cyl = (u8)pc;
    if (canblock) sleep_ms(15); else udelay(15000);     /* head settle */
    return 0;
}

static int seek(int d, int cyl) { return seek_phys(d, drv[d].dstep ? cyl * 2 : cyl); }

/* DMA channel 2: mode 46h device to memory, 4Ah memory to device */
static void dma_setup(u8 mode, u32 bytes)
{
    u32 f = cli_save();
    outb(0x0A, 0x06);
    outb(0x0C, 0);
    outb(0x0B, mode);
    outb(0x04, (u8)dmaphys);
    outb(0x04, (u8)(dmaphys >> 8));
    outb(0x81, (u8)(dmaphys >> 16));
    outb(0x0C, 0);
    outb(0x05, (u8)(bytes - 1));
    outb(0x05, (u8)((bytes - 1) >> 8));
    outb(0x0A, 0x02);
    flags_restore(f);
}

/* BIOS status from the result bytes */
static u8 status(void)
{
    u8 s0 = res[0], s1 = res[1], s2 = res[2];
    if (nres < 7) return 0x20;
    if (!(s0 & 0xC0)) return 0;
    if (s0 & 0x08) return 0x80;
    if (s1 & 0x02) return 0x03;
    if ((s1 & 0x20) || (s2 & 0x20)) return 0x10;
    if (s1 & 0x10) return 0x08;
    if ((s1 & 0x01) || (s2 & 0x01)) return 0x02;
    if (s1 & 0x84) return 0x04;
    return 0x20;
}

/* one command on one track: op 0 read, 1 write, 2 verify (read, no copy), 3 format
   (n address fields in dmabuf). Data in/out of dmabuf. */
static u8 xfer(int d, int op, int cyl, int head, int sec, int n, int eot, u8 *tbl)
{
    struct drive *dv = &drv[d];
    u8 rate = op == 3 && dv->fmtset ? dv->fmtrate : dv->rate;
    u8 gpl = rate == R250 || rate == R300 ? 0x2A : 0x1B;
    if (seek(d, cyl)) return 0x40;
    outb(CCR, rate);
    dma_setup((u8)(op == 1 || op == 3 ? 0x4A : 0x46), op == 3 ? (u32)n * 4 : (u32)n * 512);
    irqf = 0;
    if (op == 3) {
        if (fdc_out(0x4D) || fdc_out((u8)(head << 2 | d)) || fdc_out(tbl[3]) || fdc_out((u8)n) ||
            fdc_out(tbl[7]) || fdc_out(tbl[8])) { fdc_reset(); return 0x20; }
    } else {
        if (fdc_out((u8)(op == 1 ? 0x45 : 0x46)) || fdc_out((u8)(head << 2 | d)) || fdc_out((u8)cyl) ||
            fdc_out((u8)head) || fdc_out((u8)sec) || fdc_out(2) || fdc_out((u8)eot) || fdc_out(gpl) ||
            fdc_out(0xFF)) { fdc_reset(); return 0x20; }
    }
    if (wait_irq(5000)) { fdc_reset(); return 0x80; }
    results();
    outb(0x0A, 0x06);
    mcpy(bda + 0x42, res, 7);
    return status();
}

/* data rates to try, by drive type */
static const u8 rates144[] = { R500, R250, UNKNOWN };
static const u8 rates288[] = { R1M, R500, R250, UNKNOWN };
static const u8 rates12[] = { R500, R300, R250, UNKNOWN };
static const u8 rates360[] = { R250, UNKNOWN };
static const u8 *rates_for(int t)
{
    switch (t) {
    case 2: return rates12;
    case 4: return rates144;
    case 5: case 6: return rates288;
    }
    return rates360;
}

static void geometry_default(struct drive *dv)
{
    dv->heads = 2;
    dv->cyls = (u16)(dv->type == 1 || dv->dstep ? 40 : 80);
    switch (dv->rate) {
    case R1M: dv->spt = 36; break;
    case R500: dv->spt = (u16)(dv->type == 2 ? 15 : 18); break;
    default: dv->spt = 9;
    }
    dv->total = (u32)dv->cyls * dv->heads * dv->spt;
}

/* the medium: data rate (READ ID), then geometry from the boot sector */
static u8 sense(int d)
{
    struct drive *dv = &drv[d];
    const u8 *r;
    u8 s;
    if (dv->rate != UNKNOWN && dv->spt) return 0;
    if (!dv->present) return 0x80;
    spin(d);
    if (dv->rate == UNKNOWN) {
        if (recal(d)) return 0x80;
        for (r = rates_for(dv->type); *r != UNKNOWN; r++) {
            outb(CCR, *r);
            irqf = 0;
            if (fdc_out(0x4A) || fdc_out((u8)d)) { fdc_reset(); continue; }
            if (wait_irq(1000)) { fdc_reset(); continue; }
            results();
            if (nres == 7 && !(res[0] & 0xC0)) {
                dv->rate = *r;
                dv->dstep = (u8)(dv->type == 2 && *r == R300);
                break;
            }
        }
        if (dv->rate == UNKNOWN) { logf("floppy: drive %x: no medium found\r\n", d, 0, 0); return 0x0C; }
    }
    geometry_default(dv);
    s = xfer(d, 0, 0, 0, 1, 1, 1, 0);
    if (!s) {
        u8 *b = dmabuf;
        u32 spt = *(u16 *)(b + 24), heads = *(u16 *)(b + 26), bps = *(u16 *)(b + 11), tot = *(u16 *)(b + 19);
        if (!tot) tot = *(u32 *)(b + 32);
        if (bps == 512 && spt >= 8 && spt <= 63 && heads >= 1 && heads <= 2) {
            dv->spt = (u16)spt;
            dv->heads = (u16)heads;
            if (tot) dv->total = tot;
            dv->cyls = (u16)((dv->total + spt * heads - 1) / (spt * heads));
        }
    }
    logf("floppy: drive %x: rate %x, %x sectors per track\r\n", d, dv->rate, dv->spt);
    logf("floppy:   %x heads, %x sectors\r\n", dv->heads, dv->total, 0);
    return 0;
}

/* the disk change line; on a change the medium is forgotten and counted, and a seek
   tells whether a disk is in (it resets the line only then) */
static void check_change(int d)
{
    struct drive *dv = &drv[d];
    u8 was = dv->present, now = 0;
    motor_on(d);
    if (!(inb(DIR) & 0x80)) { dv->present = 1; return; }
    /* the line stays set while the drive is empty: a seek resets it only with a disk in.
       Only a disk taken out or put in is a change (not every look at an empty drive). */
    if (!seek_phys(d, 1) && !recal(d) && !(inb(DIR) & 0x80)) now = 1;
    if (was || now || dv->rate != UNKNOWN) {
        dv->gen++;
        dv->dosflag = 1;
        dv->rate = UNKNOWN;
        dv->spt = 0;
        logf("floppy: drive %x: disk changed, %s\r\n", d, (u32)(now ? "a disk is in" : "no disk"), 0);
    }
    dv->present = now;
}

static void begin(int d)
{
    if (canblock) vmm_sem_wait(lsem);
    busy = 1;
    bios_check();
    check_change(d);
}

static void end(void)
{
    motor_later();
    busy = 0;
    if (canblock) vmm_sem_signal(lsem);
}

/* ---- track cache: whole tracks read once; reads of their sectors then come from memory.
   An entry belongs to a disk generation (any change, format or MS-DOS write bumps it);
   writes through here update it. ---- */
#define NTC 4
#define TCSIZE (36 * 512UL)
struct tcent { u8 d, cyl, head, valid; u16 spt; u32 gen, use; u8 *data; };
static struct tcent tc[NTC];
static u8 *tcmem;
static u32 tcuse;

static struct tcent *tc_find(int d, int cyl, int head)
{
    int i;
    for (i = 0; i < NTC; i++) {
        struct tcent *e = &tc[i];
        if (e->valid && e->d == d && e->cyl == cyl && e->head == head && e->gen == drv[d].gen && e->spt == drv[d].spt)
            return e;
    }
    return 0;
}

static u8 xfer(int d, int op, int cyl, int head, int sec, int n, int eot, u8 *tbl);

/* sectors sec..sec+cnt-1 of one track from the cache, reading the track when needed;
   0: done, else not (the caller reads them itself) */
static int tc_read(int d, int cyl, int head, int sec, int cnt, u8 *buf)
{
    struct drive *dv = &drv[d];
    struct tcent *e;
    int i, k;
    u8 s = 0;
    if (!tcmem || !dv->spt || dv->spt > 36 || sec + cnt - 1 > dv->spt) return -1;
    if (!(e = tc_find(d, cyl, head))) {
        for (k = 0; k < 3; k++) {
            s = xfer(d, 0, cyl, head, 1, dv->spt, dv->spt, 0);
            if (!s) break;
            if (k == 1) recal(d);
        }
        if (s) return -1;                       /* a bad sector somewhere: sector by sector */
        for (e = &tc[0], i = 1; i < NTC; i++) if (!tc[i].valid || tc[i].use < e->use) e = &tc[i];
        mcpy(e->data, dmabuf, (u32)dv->spt * 512);
        e->d = (u8)d; e->cyl = (u8)cyl; e->head = (u8)head; e->spt = dv->spt; e->gen = dv->gen; e->valid = 1;
        st.sectors += dv->spt;
    } else st.cachehits += cnt;
    e->use = ++tcuse;
    mcpy(buf, e->data + (u32)(sec - 1) * 512, (u32)cnt * 512);
    return 0;
}

static void tc_write(int d, int cyl, int head, int sec, int cnt, const u8 *buf)
{
    struct tcent *e = tc_find(d, cyl, head);
    if (e && sec + cnt - 1 <= e->spt) mcpy(e->data + (u32)(sec - 1) * 512, buf, (u32)cnt * 512);
}

/* sectors from CHS through the DMA buffer, track by track, with retries.
   *done: sectors transferred */
static u8 rw(int d, int op, int cyl, int head, int sec, int n, u8 *buf, int *done)
{
    struct drive *dv = &drv[d];
    u8 s = 0;
    *done = 0;
    spin(d);
    while (n > 0) {
        int k, cnt = n, eot;
        if (dv->spt && sec <= dv->spt && cnt > dv->spt - sec + 1) cnt = dv->spt - sec + 1;
        if (cnt > (int)(DMABUF / 512)) cnt = DMABUF / 512;
        eot = dv->spt > sec + cnt - 1 ? dv->spt : sec + cnt - 1;
        if (op == 0 && !tc_read(d, cyl, head, sec, cnt, buf)) { s = 0; goto next; }
        if (op == 1) mcpy(dmabuf, buf, (u32)cnt * 512);
        for (k = 0; k < 4; k++) {
            s = xfer(d, op, cyl, head, sec, cnt, eot, 0);
            if (!s || s == 0x03) break;
            if (k == 1) recal(d);
        }
        if (s) { st.errors++; logf("floppy: drive %x: error %x at cylinder %x\r\n", d, s, cyl); break; }
        if (!op) mcpy(buf, dmabuf, (u32)cnt * 512);
        if (op == 1) tc_write(d, cyl, head, sec, cnt, buf);
        st.sectors += cnt;
    next:
        *done += cnt;
        buf += cnt * 512;
        n -= cnt;
        sec += cnt;
        if (dv->spt && sec > dv->spt) {
            sec = 1;
            if (++head >= dv->heads) { head = 0; cyl++; }
        }
    }
    return s;
}

/* ---- diskette parameter tables (INT 13h 18h answers ES:DI), in global V86 memory ----
   specify 1 and 2, motor off delay, sector size code, sectors per track, gap, data
   length, format gap, fill byte, head settle ms, motor start (1/8 s) */
static const u8 dpt[5][11] = {
    { 0xDF, 0x02, 0x25, 2, 9, 0x2A, 0xFF, 0x50, 0xF6, 15, 8 },     /* 360K, 720K */
    { 0xDF, 0x02, 0x25, 2, 15, 0x1B, 0xFF, 0x54, 0xF6, 15, 8 },    /* 1.2M */
    { 0xDF, 0x02, 0x25, 2, 18, 0x1B, 0xFF, 0x6C, 0xF6, 15, 8 },    /* 1.44M */
    { 0xDF, 0x02, 0x25, 2, 36, 0x1B, 0xFF, 0x53, 0xF6, 15, 8 },    /* 2.88M */
    { 0xDF, 0x02, 0x25, 2, 21, 0x0C, 0xFF, 0x08, 0xF6, 15, 8 },    /* DMF (1.68M) */
};
static u32 dptlin;              /* linear address of the five tables (below 1 MB), 0 = none */

void __cdecl fl_sys_crit_init(void)
{
    dptlin = vmm_gvda(sizeof dpt, 0);
    if (dptlin) mcpy((void *)dptlin, dpt, sizeof dpt);
}

/* ---- V86 INT 13h / INT 40h ---- */
#define C_EAX 7
#define C_EBX 4
#define C_ECX 6
#define C_EDX 5
#define C_EFL 11
#define C_ES 14

static void ret13(u32 *client, u8 s, int setal, u8 al)
{
    client[C_EAX] = (client[C_EAX] & 0xFFFF0000UL) | (u32)s << 8 | (setal ? al : (client[C_EAX] & 0xFF));
    if (s) client[C_EFL] |= 1; else client[C_EFL] &= ~1UL;
    laststat = s;
    bda[0x41] = s;
}

/* 0: served here, 1: on to the next handler (the BIOS) */
u32 __cdecl fl_int13(u32 intno, u32 vm, u32 *client)
{
    u8 ah = (u8)(client[C_EAX] >> 8), al = (u8)client[C_EAX], dl = (u8)client[C_EDX];
    u8 ch = (u8)(client[C_ECX] >> 8), cl = (u8)client[C_ECX], dh = (u8)(client[C_EDX] >> 8);
    struct drive *dv;
    int d = dl, done = 0;
    u8 s = 0;
    if (ah == 0x00 && (intno == 0x40 || dl < 0x80)) {
        /* reset; a hard disk reset reaches the floppy BIOS through INT 40h */
        if (canblock) vmm_sem_wait(lsem);
        busy = 1; bios_check(); fdc_reset(); busy = 0;
        if (canblock) vmm_sem_signal(lsem);
        ret13(client, 0, 0, 0);
        return 0;
    }
    if (dl >= 2 || !drv[d].type) return 1;
    dv = &drv[d];
    st.v86calls++;
    switch (ah) {
    case 0x01:
        ret13(client, laststat, 1, laststat);
        return 0;
    case 0x02: case 0x03: case 0x04: case 0x05: {
        u8 *buf = (u8 *)(*(u32 *)(vm + 4) + (client[C_ES] & 0xFFFF) * 16 + (client[C_EBX] & 0xFFFF));
        begin(d);
        if (dv->dosflag) { dv->dosflag = 0; s = 0x06; }
        else if (!dv->present) s = 0x80;
        else if (ah == 0x05) {
            u32 vec = *(u32 *)(bda - 0x400 + 0x1E * 4);
            u8 *tbl = bda - 0x400 + (vec >> 16) * 16 + (vec & 0xFFFF);
            int n = al && al < 64 ? al : tbl[4], k;
            if (!dv->fmtset) {
                dv->fmtrate = dv->rate != UNKNOWN ? dv->rate : rates_for(dv->type)[0];
                dv->fmtdstep = dv->dstep;
                dv->fmtset = 1;
            }
            dv->dstep = dv->fmtdstep;
            spin(d);
            mcpy(dmabuf, buf, (u32)n * 4);
            for (k = 0; k < 3; k++) {
                s = xfer(d, 3, ch, dh, 0, n, 0, tbl);
                if (!s || s == 0x03) break;
                recal(d);
            }
            dv->rate = dv->fmtrate;
            dv->spt = 0;
            dv->gen++;
        } else {
            if (al == 0 || (cl & 0x3F) == 0) s = 0x01;
            else if ((s = sense(d)) == 0) {
                s = rw(d, ah - 2, ch | (cl & 0xC0) << 2, dh, cl & 0x3F, al, buf, &done);
                if (ah == 0x03 && done) dv->gen++;
            }
        }
        end();
        ret13(client, s, ah != 0x05, (u8)done);
        return 0;
    }
    case 0x16:
        begin(d);
        if (dv->dosflag || !dv->present) { dv->dosflag = 0; s = 0x06; }
        end();
        ret13(client, s, 0, 0);
        return 0;
    case 0x17:                  /* format type: 1 360K/360K, 2 360K/1.2M, 3 1.2M, 4 720K */
        if (al < 1 || al > 4 || (al == 1 && dv->type != 1) || ((al == 2 || al == 3) && dv->type != 2) ||
            (al == 4 && dv->type < 3)) s = 0x0C;
        else {
            dv->fmtset = 1;
            dv->fmtrate = al == 3 ? R500 : al == 2 ? R300 : R250;
            dv->fmtdstep = (u8)(al == 2);
        }
        ret13(client, s, 0, 0);
        return 0;
    case 0x18: {                /* format medium: CH/CL maximum cylinder, sectors per track */
        u32 spt = cl & 0x3F, cyls = (ch | (cl & 0xC0) << 2) + 1;
        int t = -1, ok = 0;
        u8 rate = R250, ds = 0;
        switch (spt) {
        case 9:
            if (dv->type == 1 && cyls <= 40) ok = 1;
            else if (dv->type == 2 && cyls <= 40) { ok = 1; rate = R300; ds = 1; }
            else if (dv->type >= 3 && cyls <= 80) ok = 1;
            t = 0;
            break;
        case 15: ok = dv->type == 2 && cyls <= 80; rate = R500; t = 1; break;
        case 18: ok = dv->type >= 4 && cyls <= 80; rate = R500; t = 2; break;
        case 21: ok = dv->type >= 4 && cyls <= 82; rate = R500; t = 4; break;
        case 36: ok = dv->type >= 5 && cyls <= 80; rate = R1M; t = 3; break;
        }
        if (!ok || !dptlin) s = 0x0C;
        else {
            dv->fmtset = 1;
            dv->fmtrate = rate;
            dv->fmtdstep = ds;
            client[C_ES] = (client[C_ES] & 0xFFFF0000UL) | ((dptlin + t * 11) >> 4);
            client[0] = (client[0] & 0xFFFF0000UL) | ((dptlin + t * 11) & 15);    /* DI */
        }
        ret13(client, s, 0, 0);
        return 0;
    }
    }
    return 1;
}

/* ---- BlockDev ---- */
struct bcb {
    u32 next;
    u16 cmd, status;
    u32 flags, cplt, sec_lo, sec_hi, count, buf;
};
/* the BlockDev device descriptor and, after it, what FAT32.386 looks for */
struct fbdd {
    u32 next;
    u8 major, minor, type, int13;
    u32 flags, name, maxsec_lo, maxsec_hi, secsize, heads, cyls, spt;
    void (__cdecl *sync)(void);
    void (__cdecl *cmd)(void);
    u32 rsv[16];
    u32 magic;                  /* +70h 'FLPY' */
    u32 (__cdecl *media)(struct fbdd *);   /* +74h bit 31: a disk is in; bits 0-30: changes */
    u32 unit;                   /* +78h */
    u32 rsv2;
};
#define FLPY 0x59504C46UL
static struct fbdd fb[2];

/* BlockDev status: 0 ok, 14h media error, 17h write protected, 18h not ready */
void __cdecl fl_bdcmd(struct fbdd *b, struct bcb *c)
{
    int d = (int)b->unit, done;
    struct drive *dv = &drv[d];
    u32 lba = c->sec_lo, n = c->count;
    u8 *buf = (u8 *)c->buf, s = 0;
    st.bdcalls++;
    begin(d);
    if (c->cmd > 2) s = 0x01;
    else if (!dv->present) s = 0x80;
    else if (!(s = sense(d))) {
        if (lba + n > dv->total || c->sec_hi) s = 0x04;
        while (!s && n) {
            u32 cyl = lba / (dv->spt * dv->heads), head = lba / dv->spt % dv->heads, sec = lba % dv->spt + 1;
            u32 cnt = dv->spt - sec + 1;
            if (cnt > n) cnt = n;
            s = rw(d, c->cmd, (int)cyl, (int)head, (int)sec, (int)cnt, buf, &done);
            lba += cnt; n -= cnt; buf += cnt * 512;
        }
    }
    end();
    c->status = (u16)(!s ? 0 : s == 0x03 ? 0x17 : s == 0x80 || s == 0x0C ? 0x18 : 0x14);
}

/* FAT32.386: before each request on the drive */
static u32 __cdecl fl_media(struct fbdd *b)
{
    int d = (int)b->unit;
    begin(d);
    end();
    return drv[d].gen & 0x7FFFFFFFUL | (drv[d].present ? 0x80000000UL : 0);
}

/* ---- IRQ 6 ---- */
void __cdecl fl_irq(u32 h)
{
    irqf = 1;
    vpicd_eoi(h);
    if (canblock) vmm_sched_event();
}

/* Init_Complete: from here on waits block */
void __cdecl fl_init_complete(void) { canblock = 1; }

/* ---- PM/V86 API: AX 0 version, 1 status to ES:DI (CX bytes) ---- */
void __cdecl fl_api(u32 *client, u32 lin)
{
    u32 n, i;
    client[C_EFL] &= ~1UL;
    if ((client[C_EAX] & 0xFFFF) == 0) { client[C_EAX] = (client[C_EAX] & 0xFFFF0000UL) | 0x0100; return; }
    if ((client[C_EAX] & 0xFFFF) != 1 || lin == 0xFFFFFFFFUL) { client[C_EFL] |= 1; return; }
    for (i = 0; i < 2; i++) {
        st.d[i].type = drv[i].type;
        st.d[i].rate = drv[i].rate;
        st.d[i].present = drv[i].present;
        st.d[i].spt = (u8)drv[i].spt;
        st.d[i].heads = (u8)drv[i].heads;
        st.d[i].cyls = (u8)drv[i].cyls;
        st.d[i].total = drv[i].spt ? drv[i].total : 0;
        st.d[i].gen = drv[i].gen;
    }
    n = client[C_ECX] & 0xFFFF;
    if (n > sizeof(st)) n = sizeof(st);
    mcpy((void *)lin, &st, n);
    client[C_EAX] = (client[C_EAX] & 0xFFFF0000UL) | n;
}

/* ---- Device_Init: 1 = failed (nothing hooked yet) ---- */
static struct { u16 irq, opt; u32 hw, virt, eoi, mask, iret, ito; } vid;
static const char *names[2] = { "FLOPPY A", "FLOPPY B" };

u32 __cdecl fl_device_init(u32 vm, u32 *client)
{
    const char *s;
    u8 cmos;
    int i;
    (void)client;
    /* static data set here: the Windows 3.1 loader does not zero what is not in the file */
    mset(drv, 0, sizeof(drv)); mset(fb, 0, sizeof(fb)); mset(&st, 0, sizeof(st)); mset(res, 0, sizeof(res));
    ndrv = 0; dor = 0x0C; motor_t[0] = motor_t[1] = 0; tmo = 0; irqf = 0; irqh = 0; busy = 0; laststat = 0; nres = 0;
    canblock = 0; wtmo = 0; mset(tc, 0, sizeof(tc)); tcuse = 0; tcmem = 0;
    wsem = vmm_sem_create(0);
    lsem = vmm_sem_create(1);
    st.ver = 0x100; st.size = sizeof(st);
    s = vmm_profile_string("FLOPPY", "Debug");
    dbg = s && (*s == '1' || *s == 'y' || *s == 'Y' || *s == 'o' || *s == 'O');
    s = vmm_profile_string("FLOPPY", "SpinUp");
    for (spinup = 0; s && *s >= '0' && *s <= '9'; s++) spinup = spinup * 10 + (u32)(*s - '0');
    if (!s) spinup = 500;
    bda = (u8 *)(*(u32 *)(vm + 4) + 0x400);
    outb(0x70, 0x10);
    cmos = inb(0x71);
    drv[0].type = (u8)(cmos >> 4);
    drv[1].type = (u8)(cmos & 15);
    if (!(bda[0x10] & 1)) drv[0].type = drv[1].type = 0;   /* equipment word: no floppy drives */
    else if (!(bda[0x10] & 0x40)) drv[1].type = 0;          /* one drive */
    for (i = 0; i < 2; i++) {
        if (drv[i].type > 6) drv[i].type = 0;
        if (drv[i].type) ndrv = i + 1;
        drv[i].rate = UNKNOWN;
        drv[i].recal = 1;
    }
    logf("floppy: init, CMOS drive types %x, equipment %x\r\n", cmos, *(u16 *)(bda + 0x10), 0);
    if (!ndrv) { logf("floppy: no floppy drives\r\n", 0, 0, 0); return 1; }
    if (inb(MSR) == 0xFF) { logf("floppy: no controller at 3F0h\r\n", 0, 0, 0); return 1; }
    /* 8 pages, physically contiguous, 32 KB aligned, below 16 MB (fixed, aligned: init only) */
    dmabuf = (u8 *)vmm_page_alloc(8, 7, 0xFFF, 2 | 4 | 8, &dmaphys);
    if (!dmabuf || dmaphys >= 0x1000000UL - DMABUF || (dmaphys & 0x7FFF)) {
        logf("floppy: no DMA buffer (%x at %x)\r\n", (u32)dmabuf, dmaphys, 0);
        return 1;
    }
    /* the track cache: 4 tracks of up to 36 sectors, locked (any context may read it) */
    {
        u32 ph, i;
        tcmem = (u8 *)vmm_page_alloc((NTC * TCSIZE + 4095) / 4096, 0, 0xFFFFF, 8, &ph);
        if (tcmem) for (i = 0; i < NTC; i++) tc[i].data = tcmem + i * TCSIZE;
    }
    if (!wsem || !lsem) { logf("floppy: no semaphores\r\n", 0, 0, 0); return 1; }
    vid.irq = 6; vid.opt = 0; vid.hw = (u32)thk_irq; vid.virt = vid.eoi = vid.mask = vid.iret = 0; vid.ito = 500;
    irqh = vpicd_virtualize(&vid);
    if (!irqh) { logf("floppy: IRQ 6 is taken by another driver\r\n", 0, 0, 0); return 1; }
    /* from here on the controller is ours */
    bda[0x40] = 0; bda[0x3F] = 0;
    dor_write();                /* motors off, controller enabled */
    vpicd_unmask(irqh);
    st.irqok = (u8)!fdc_reset();
    vmm_hook_v86(0x13);
    vmm_hook_v86(0x40);
    st.ndrv = (u8)ndrv;
    for (i = 0; i < ndrv; i++) if (drv[i].type) {
        static const u8 bdt[7] = { 7, 0, 1, 2, 7, 7, 7 };
        struct fbdd *b = &fb[i];
        b->major = 3; b->minor = 0x0A;
        b->type = bdt[drv[i].type];
        b->int13 = (u8)i;
        b->flags = 2 | 4;       /* writeable, removable; not an INT 13h (FastDisk) drive */
        b->name = (u32)names[i];
        b->maxsec_lo = drv[i].type >= 5 ? 5760 : drv[i].type == 4 ? 2880 : drv[i].type == 2 ? 2400 : drv[i].type == 3 ? 1440 : 720;
        b->secsize = 512; b->heads = 2;
        b->cyls = drv[i].type == 1 ? 40 : 80;
        b->spt = b->maxsec_lo / b->cyls / 2;
        b->sync = thk_bdsync;
        b->cmd = thk_bdcmd;
        b->magic = FLPY;
        b->media = fl_media;
        b->unit = (u32)i;
        if (bd_register(b)) logf("floppy: drive %x: BlockDev refused it\r\n", i, 0, 0);
        logf("floppy: drive %x: type %x, BlockDev %x\r\n", i, drv[i].type, (u32)b);
    }
    logf("floppy: DMA buffer %x (physical %x), IRQ handle %x\r\n", (u32)dmabuf, dmaphys, irqh);
    return 0;
}

/* Windows' exit: motors off, and the BIOS left to find out the rest itself */
void __cdecl fl_system_exit(u32 vm, u32 *client)
{
    int i;
    u32 f;
    (void)vm; (void)client;
    if (!irqh) return;
    f = cli_save();
    if (tmo) vmm_cancel_timeout(tmo);
    tmo = 0;
    flags_restore(f);
    dor = 0x0C;
    dor_write();
    outb(0x0A, 0x06);
    bda[0x3E] = 0;              /* recalibrate before use */
    bda[0x3F] = 0;              /* motors off */
    bda[0x40] = 0;
    bda[0x41] = 0;
    for (i = 0; i < 2; i++) bda[0x90 + i] = 0;      /* medium not established */
    logf("floppy: exit\r\n", 0, 0, 0);
}

/*
 * A boot loader for the GD32F303 chips of Creality's filament units, written for scribbler:
 * Creality's own loaders - the 12 or 16 KiB below a unit's program - are in no firmware package.
 * This one is not theirs and holds nothing of theirs; it does what the printers' power-on tools
 * (/usr/bin/mcu_util_485, mcu_util_can) and the units' programs need of a loader.  One source,
 * built for each kind of unit (build.sh has the table: where the program begins, the class
 * address and kind, RS-485 on USART1 or CAN on CAN0):
 *
 *   frames  f7, address, length (of what follows), flag, command, data, CRC-8 (polynomial 7)
 *           from the length on; on RS-485 at 230400 baud on USART1 (PA2 out, PA3 in); on CAN at
 *           500 kbit/s on CAN0 (PA11 in, PA12 out; PA15 low for the nano's transceiver), the
 *           printer's bytes on identifier 3a1, ours on the unit's (431, the nano 435), in pieces
 *           of 8 one behind the other
 *   a1 LO HI          "who is there" for a range of addresses that holds the class address (fa for
 *                     the nano and the lite, fe for the box, f9 for the mini, fb for the tag
 *                     reader): answered from it with the kind, 01 (in the loader) and the chip's
 *                     12-byte number
 *   a0 ADDR NUMBER    take this address (if the number is this chip's): the same answer, from ADDR
 *   f0 00             the version, 25 characters: the board's name, "-", the program's version
 *                     (cfs4_000_000 when there is no whole program: the tool then writes one)
 *   f0 03             "sector size": c1, with which the tool sends 252 bytes a frame
 *   f0 01             a new program follows: 75; then its length (4 bytes, low first): 75; then
 *                     the program in frames of nothing but data: 75 for each, 20 for the last when
 *                     what was written is a whole program, 21 when it is not, 1f for a bad length
 *   f0 02             start the program: 75, and it is started if it is whole
 *   f0 06             "erase the private pages" (asked of boxes): 20, nothing erased
 *   0b 01 (to ff)     start the program, no answer;  0b 00, 56: stay (an update begun is forgotten)
 * The block at 0x08000100: the board's name (12 characters: the version's first half), at
 * 0x0800010c the kind, at 0x0800010d the self-start time in seconds (0: none of its own) - filled
 * in by whoever makes the chip's flash (the emulator's unit frame).
 * The CFS mini's program marks its way into the loader: 0x8a in the last byte of RAM before it
 * resets the chip; that mark (cleared) keeps the loader from starting the program by itself.
 * A whole program: Creality's images carry at 0x200 their version (12 characters), a CRC-16
 * (polynomial 8005, over the image with these two fields as zeros) and their length.
 * By itself the loader starts a whole program WAIT_MS after the reset or after the last frame
 * meant for it - or, when the block gives a self-start time, that many seconds after the reset if
 * no frame came for it by then: as a real CFS box, whose program starts by itself a few seconds
 * after power-on, so that a printer without Creality's tool (AFC on a K1, say) finds it running.
 * Once a tool has spoken to it (the printer's start-up script: 56 to the program, which resets
 * into the loader, then 0b 00 to all), the loader waits WAIT_MS after its last frame as before.  It runs on the chip's internal 8 MHz oscillator and leaves the chip as a reset
 * does; the program sets up everything itself.  The loader keeps below the program and writes
 * only where the program goes: never the pages from APP_END on, where a program keeps its
 * settings and the unit's serial number.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

#define REG(a)          (*(volatile u32 *)(a))
#define RCU_APB2EN      REG(0x40021018)
#define RCU_APB1EN      REG(0x4002101c)
#define GPIOA_CTL0      REG(0x40010800)
#define GPIOA_BOP       REG(0x40010810)
#define US_STAT         REG(0x40004400)
#define US_DATA         REG(0x40004404)
#define US_BAUD         REG(0x40004408)
#define US_CTL0         REG(0x4000440c)
#define FMC_KEY         REG(0x40022004)
#define FMC_STAT        REG(0x4002200c)
#define FMC_CTL         REG(0x40022010)
#define FMC_ADDR        REG(0x40022014)
#define ST_CTRL         REG(0xe000e010)
#define ST_LOAD         REG(0xe000e014)
#define ST_VAL          REG(0xe000e018)
#define NVIC_ISER1      REG(0xe000e104)
#define NVIC_ICER1      REG(0xe000e184)
#define NVIC_ICPR1      REG(0xe000e284)
#define SCB_ICSR        REG(0xe000ed04)
#define NVIC_ISER0      REG(0xe000e100)
#define NVIC_ICER0      REG(0xe000e180)
#define NVIC_ICPR0      REG(0xe000e280)
#define UID             ((const u8 *)0x1ffff7e8)

/* the variant (build.sh): APP, APP_END, CLASS, LINK_CAN with CAN_TX, NAME, NONE, MARK */
#ifndef APP
#error "build.sh gives the variant's parameters"
#endif
#define PAGE            0x800u
#define HDR_VERSION     0x200
#define HDR_CRC         0x20c
#define HDR_LEN         0x20e
#define WAIT_MS         30000u
#define MARK_AT         ((volatile u8 *)0x2000bfff)     /* the mini's "stay in the loader" (MARK) */

#if LINK_CAN
/* CAN0 (bxCAN in GigaDevice's names) */
#define CAN_CTL         REG(0x40006400)
#define CAN_STAT        REG(0x40006404)
#define CAN_TSTAT       REG(0x40006408)
#define CAN_RFIFO0      REG(0x4000640c)
#define CAN_INTEN       REG(0x40006414)
#define CAN_BT          REG(0x4000641c)
#define CAN_TMI(n)      REG(0x40006580 + 0x10 * (n))
#define CAN_TMP(n)      REG(0x40006584 + 0x10 * (n))
#define CAN_TMDATA0(n)  REG(0x40006588 + 0x10 * (n))
#define CAN_TMDATA1(n)  REG(0x4000658c + 0x10 * (n))
#define CAN_RFIFOMI0    REG(0x400065b0)
#define CAN_RFIFOMP0    REG(0x400065b4)
#define CAN_RFIFOMDATA00 REG(0x400065b8)
#define CAN_RFIFOMDATA10 REG(0x400065bc)
#define CAN_FCTL        REG(0x40006600)
#define CAN_FMCFG       REG(0x40006604)
#define CAN_FSCFG       REG(0x4000660c)
#define CAN_FAFIFO      REG(0x40006614)
#define CAN_FW          REG(0x4000661c)
#define CAN_F0DATA0     REG(0x40006640)
#define CAN_F0DATA1     REG(0x40006644)
#define GPIOA_CTL1      REG(0x40010804)
#define GPIOA_BC        REG(0x40010814)
#define CAN_RX0_IRQ     20
#endif
#define RESEND_MS       450u                /* the tool sends a frame again after 500 ms without an answer */

enum { ACK = 0x75, NACK = 0x1f, DONE = 0x20, FAIL = 0x21 };
enum { IDLE, WANT_LEN, WANT_DATA, WRITTEN };

/* the board's name, where a tool that makes a chip's image can find and change it */
__attribute__((section(".boardname"), used)) const volatile struct {
    char name[12] __attribute__((nonstring));
    u8 kind;
    u8 self_s;                              /* seconds to the program's start by itself when nobody speaks (0: WAIT_MS) */
} board = { NAME, KIND, 0 };

static volatile u32 now_ms;
static volatile u8 ring[512];                 /* bytes come in by interrupt and wait here */
static volatile u32 ring_in;
static u32 ring_out;
static u8 my_addr;                          /* 0: none given yet */
static u8 frame[3 + 255];
static u32 have, last_byte_ms, accepted_ms;
static int state;
static u32 total, got, erased_to, sent_ms;
static u16 run_crc, want_crc;
static u8 prev[252];
static u32 prev_len;
static u8 prev_answer;
static int app_ok;
static int stay;                            /* the program asked to stay in the loader (MARK) */
static int spoken;                          /* a frame meant for the loader has come since the reset */

void systick(void)
{
    now_ms++;
}

#if !LINK_CAN
void usart1(void)
{
    while (US_STAT & (1 << 5 | 1 << 3)) {       /* a byte; or one was lost, which reading clears (its frame fails its CRC) */
        ring[ring_in % sizeof(ring)] = (u8)US_DATA;
        ring_in++;
    }
}
#else
/* a CAN frame from the printer (the filter lets only 3a1 in): its bytes into the ring */
void can_rx0(void)
{
    while (CAN_RFIFO0 & 3) {
        u32 n = CAN_RFIFOMP0 & 15, d0 = CAN_RFIFOMDATA00, d1 = CAN_RFIFOMDATA10, i;

        for (i = 0; i < n && i < 8; i++) {
            ring[ring_in % sizeof(ring)] = (u8)((i < 4 ? d0 : d1) >> (8 * (i & 3)));
            ring_in++;
        }
        CAN_RFIFO0 = 1 << 5;                    /* that one has been read */
    }
}
#endif

static void idle(void)
{
    __asm__ volatile("wfi");
}

static u8 crc8(const u8 *p, u32 n)
{
    u8 c = 0;

    while (n--) {
        int i;

        c ^= *p++;
        for (i = 0; i < 8; i++) {
            c = c & 0x80 ? (u8)(c << 1) ^ 7 : (u8)(c << 1);
        }
    }
    return c;
}

static u16 crc16_byte(u16 c, u8 b)
{
    static const u16 t[16] = { 0x0000, 0x8005, 0x800f, 0x000a, 0x801b, 0x001e, 0x0014, 0x8011,
                               0x8033, 0x0036, 0x003c, 0x8039, 0x0028, 0x802d, 0x8027, 0x0022 };

    c = (u16)(c << 4) ^ t[((c >> 12) ^ (b >> 4)) & 15];
    c = (u16)(c << 4) ^ t[((c >> 12) ^ b) & 15];
    return c;
}

/* a byte of the image at `at`, as the CRC takes it */
static u16 crc16_image(u16 c, u32 at, u8 b)
{
    return crc16_byte(c, at >= HDR_CRC && at < HDR_LEN + 4 ? 0 : b);
}

static u32 word_at(const u8 *p)
{
    return p[0] | p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* what is in the chip from APP on is a whole program */
static int program_whole(void)
{
    const u8 *p = (const u8 *)APP;
    u32 len = word_at(p + HDR_LEN), sp = word_at(p), pc = word_at(p + 4), i;
    u16 c = 0;

    if (len < HDR_LEN + 4 || len > APP_END - APP || (sp >> 20) != 0x200 || !(pc & 1) || pc < APP || pc >= APP + len) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        c = crc16_image(c, i, p[i]);
    }
    return c == (p[HDR_CRC] | p[HDR_CRC + 1] << 8);
}

#if !LINK_CAN
static void put(u8 b)
{
    while (!(US_STAT & (1 << 7))) {
    }
    US_DATA = b;
}

static void flush(void)
{
}
#else
static u8 out[3 + 255 + 3];
static u32 nout;

static void put(u8 b)
{
    if (nout < sizeof(out)) {
        out[nout++] = b;
    }
}

/* the frame in pieces of 8, each into a free mailbox as soon as there is one: back to back */
static void flush(void)
{
    u32 at;

    for (at = 0; at < nout; at += 8) {
        u32 n = nout - at < 8 ? nout - at : 8, w[2] = { 0, 0 }, i, mb;

        while (!(CAN_TSTAT & (7u << 26))) {
        }
        mb = CAN_TSTAT >> 24 & 3;               /* the first empty one */
        for (i = 0; i < n; i++) {
            w[i / 4] |= (u32)out[at + i] << (8 * (i & 3));
        }
        CAN_TMP(mb) = n;
        CAN_TMDATA0(mb) = w[0];
        CAN_TMDATA1(mb) = w[1];
        CAN_TMI(mb) = (u32)CAN_TX << 21 | 1;    /* a standard identifier; send */
    }
    nout = 0;
}
#endif

static void send(u8 from, u8 cmd, const u8 *data, u32 n)
{
    u8 head[3] = { (u8)(n + 3), 0, cmd }, c;
    u32 i;

    /* the CRC is over length, flag, command and data */
    c = 0;
    for (i = 0; i < 3 + n; i++) {
        u8 b = i < 3 ? head[i] : data[i - 3];
        int k;

        c ^= b;
        for (k = 0; k < 8; k++) {
            c = c & 0x80 ? (u8)(c << 1) ^ 7 : (u8)(c << 1);
        }
    }
    put(0xf7);
    put(from);
    for (i = 0; i < 3; i++) {
        put(head[i]);
    }
    for (i = 0; i < n; i++) {
        put(data[i]);
    }
    put(c);
    flush();
    sent_ms = now_ms;
}

static void answer(u8 status)
{
    send(my_addr, 0xf0, &status, 1);
    prev_answer = status;
}

static void who(u8 from, u8 cmd)
{
    u8 d[14];
    int i;

    d[0] = board.kind;
    d[1] = 1;
    for (i = 0; i < 12; i++) {
        d[2 + i] = UID[i];
    }
    send(from, cmd, d, 14);
}

static void wait_ms(u32 ms)
{
    u32 until = now_ms + ms;

    while ((int)(until - now_ms) > 0) {
        idle();
    }
}

static void fmc_wait(void)
{
    while (FMC_STAT & 1) {
    }
}

static void fmc_open(void)
{
    if (FMC_CTL & (1 << 7)) {
        FMC_KEY = 0x45670123;
        FMC_KEY = 0xcdef89ab;
    }
    FMC_STAT = 0x34;
}

static void fmc_close(void)
{
    FMC_CTL |= 1 << 7;
}

static void fmc_erase(u32 page)
{
    FMC_CTL |= 1 << 1;
    FMC_ADDR = page;
    FMC_CTL |= 1 << 6;
    fmc_wait();
    FMC_CTL &= ~(1u << 1);
}

/* `n` bytes at `at` (a multiple of 4); what is left of the last word stays ff.  False: what is there is not what was written. */
static int fmc_write(u32 at, const u8 *p, u32 n)
{
    u32 i;
    int ok = 1;

    FMC_CTL |= 1;
    for (i = 0; i < n; i += 4) {
        u32 w = 0xffffffff, k;

        for (k = 0; k < 4 && i + k < n; k++) {
            w = (w & ~(0xffu << (8 * k))) | (u32)p[i + k] << (8 * k);
        }
        REG(at + i) = w;
        fmc_wait();
        ok &= REG(at + i) == w;
    }
    FMC_CTL &= ~1u;
    return ok;
}

static void start_program(void)
{
    u32 sp = REG(APP), pc = REG(APP + 4);

#if !LINK_CAN
    while (!(US_STAT & (1 << 6))) {             /* the last answer has left */
    }
    __asm__ volatile("cpsid i");
    US_CTL0 = 0;
    NVIC_ICER1 = 1 << (38 - 32);
    NVIC_ICPR1 = 1 << (38 - 32);
#else
    while ((CAN_TSTAT & (7u << 26)) != (7u << 26)) {     /* the last answer has left */
    }
    __asm__ volatile("cpsid i");
    CAN_INTEN = 0;
    CAN_CTL = 1 << 15;                          /* the controller reset: as after power-on */
    NVIC_ICER0 = 1 << CAN_RX0_IRQ;
    NVIC_ICPR0 = 1 << CAN_RX0_IRQ;
    GPIOA_CTL1 = 0x44444444;
#endif
    ST_CTRL = 0;
    SCB_ICSR = 1 << 25;                         /* no SysTick left pending */
    GPIOA_CTL0 = 0x44444444;
    RCU_APB1EN = 0;
    RCU_APB2EN = 0;
    __asm__ volatile("msr msp, %0\n cpsie i\n bx %1" : : "r"(sp), "r"(pc));
    for (;;) {
    }
}

static void version(void)
{
    u8 v[25];
    const u8 *p = (const u8 *)(APP + HDR_VERSION);
    static __attribute__((nonstring)) const char none[12] = NONE;
    int i;

    for (i = 0; i < 12; i++) {
        v[i] = board.name[i];
        v[13 + i] = app_ok ? p[i] : none[i];
    }
    v[12] = '-';
    send(my_addr, 0xf0, v, 25);
}

static void data_in(const u8 *d, u32 n)
{
    u32 i, at = APP + got;
    int ok;

    if (n == prev_len && now_ms - sent_ms >= RESEND_MS) {
        for (i = 0; i < n && d[i] == prev[i]; i++) {
        }
        if (i == n) {                           /* the tool did not hear the answer and sent the frame again */
            answer(prev_answer);
            return;
        }
    }
    if (state != WANT_DATA) {
        return;
    }
    if (n > total - got || ((got & 3) != 0)) {
        answer(FAIL);
        state = IDLE;
        return;
    }
    fmc_open();
    while (erased_to < at + n) {
        fmc_erase(erased_to);
        erased_to += PAGE;
    }
    ok = fmc_write(at, d, n);
    fmc_close();
    for (i = 0; i < n; i++) {
        if (got + i == HDR_CRC) {
            want_crc = d[i];
        } else if (got + i == HDR_CRC + 1) {
            want_crc |= d[i] << 8;
        }
        run_crc = crc16_image(run_crc, got + i, d[i]);
        prev[i] = d[i];
    }
    prev_len = n;
    got += n;
    if (!ok) {
        answer(FAIL);
        state = IDLE;
    } else if (got < total) {
        answer(ACK);
    } else {
        app_ok = run_crc == want_crc && program_whole();
        state = WRITTEN;
        answer(app_ok ? DONE : FAIL);
    }
}

static void loader_frame(const u8 *d, u32 n)
{
    if (state == WANT_LEN && n == 4) {
        total = word_at(d);
        if (total < HDR_LEN + 4 || total > APP_END - APP) {
            state = IDLE;
            answer(NACK);
            return;
        }
        got = 0;
        erased_to = APP;
        run_crc = want_crc = 0;
        prev_len = 0;
        app_ok = 0;
        state = WANT_DATA;
        answer(ACK);
        return;
    }
    if (state == WANT_DATA || (state == WRITTEN && n > 1)) {
        data_in(d, n);
        return;
    }
    if (n != 1) {
        return;
    }
    switch (d[0]) {
    case 0x00:
        version();
        break;
    case 0x03:
        answer(0xc1);
        break;
    case 0x01:
        state = WANT_LEN;
        answer(ACK);
        break;
    case 0x06:
        answer(DONE);
        break;
    case 0x02:
        answer(ACK);
        if (app_ok) {
            start_program();
        }
        break;
    default:
        answer(NACK);
        break;
    }
}

static void frame_in(void)
{
    u8 to = frame[1], cmd = frame[4];
    const u8 *d = frame + 5;
    u32 n = frame[2] - 3u, i;

    if (to != CLASS && to != 0xff && to != 0xeb && !(my_addr && to == my_addr)) {
        return;
    }
    switch (cmd) {
    case 0xa1:
        if (n >= 2 && to != 0xeb && ((d[0] <= CLASS && CLASS <= d[1]) || (my_addr && d[0] <= my_addr && my_addr <= d[1]))) {
            /* a few ms apart from another unit's answer, by the chip's number */
            wait_ms((UID[0] ^ UID[4] ^ UID[8] ^ UID[11]) % 60);
            who(CLASS, 0xa1);
            break;
        }
        return;
    case 0xa0:
        if (n < 13 || to == 0xeb) {
            return;
        }
        for (i = 0; i < 12; i++) {
            if (d[1 + i] != UID[i]) {
                return;
            }
        }
        if (d[0] == 0 || d[0] >= 0xf0) {
            return;
        }
        my_addr = d[0];
        who(my_addr, 0xa0);
        break;
    case 0xf0:
        if (!my_addr || to != my_addr) {
            return;
        }
        loader_frame(d, n);
        break;
    case 0x0b:
        if (to != 0xff || n < 1) {
            return;
        }
        if (d[0] == 1 && state != WANT_LEN && state != WANT_DATA && app_ok) {
            start_program();
        }
        if (d[0] == 0) {
            state = IDLE;
        }
        break;
    case 0x56:
        state = IDLE;
        break;
    default:
        return;                                 /* the program's commands: not here */
    }
    accepted_ms = now_ms;
    spoken = 1;
}

static void byte_in(u8 b)
{
    if (have && now_ms - last_byte_ms > 100) {
        have = 0;
    }
    last_byte_ms = now_ms;
    if (!have && b != 0xf7) {
        return;
    }
    frame[have++] = b;
    if (have == 3 && frame[2] < 3) {
        have = 0;
        return;
    }
    if (have >= 3 && have == 3u + frame[2]) {
        have = 0;
        if (crc8(frame + 2, frame[2]) == frame[2 + frame[2]]) {
            frame_in();
        }
    }
}

void reset(void)
{
    extern u32 _sidata, _sdata, _edata, _sbss, _ebss;
    u32 *s = &_sidata, *d;

    for (d = &_sdata; d < &_edata; ) {
        *d++ = *s++;
    }
    for (d = &_sbss; d < &_ebss; ) {
        *d++ = 0;
    }
#if MARK
    if (*MARK_AT == 0x8a) {                     /* the program asked for the loader: stay */
        stay = 1;
        *MARK_AT = 0;
    }
#endif
    ST_LOAD = 8000 - 1;                         /* a millisecond of the internal 8 MHz */
    ST_VAL = 0;
    ST_CTRL = 7;
    RCU_APB2EN |= 1 << 2 | 1;                   /* port A, alternate functions */
#if !LINK_CAN
    RCU_APB1EN |= 1 << 17;                      /* USART1 */
    GPIOA_BOP = 1 << 3;
    GPIOA_CTL0 = (GPIOA_CTL0 & ~0xff00u) | 0x8b00;  /* PA2: the USART's output; PA3: input, pulled up */
    US_BAUD = 35;                               /* 8 MHz / 230400 */
    US_CTL0 = 1 << 13 | 1 << 5 | 1 << 3 | 1 << 2;   /* on; an interrupt for a byte that has come; send; receive */
    NVIC_ISER1 = 1 << (38 - 32);
#else
    RCU_APB1EN |= 1 << 25;                      /* CAN0 */
    GPIOA_BOP = 1 << 11;
    /* PA11: input, pulled up; PA12: the controller's output; PA15: low (the transceiver awake, on the nano's board) */
    GPIOA_CTL1 = (GPIOA_CTL1 & ~0xf00ff000u) | 0x100b8000u;
    GPIOA_BC = 1 << 15;
    CAN_CTL = (CAN_CTL & ~2u) | 1;              /* out of sleep, into initialisation */
    while (!(CAN_STAT & 1)) {
    }
    CAN_CTL = 1 | 1 << 6 | 1 << 2;              /* bus-off left by itself; the mailboxes send in the order they were filled
                                                   (by identifier, all being ours, a later piece could pass an earlier one) */
    CAN_BT = 0 << 24 | 1 << 20 | 12 << 16 | 0;  /* 500 kbit/s from 8 MHz: 16 quanta (1 + 13 + 2), prescaler 1 */
    CAN_FCTL |= 1;                              /* the filters: bank 0, 32 bits, mask: 3a1, standard, data */
    CAN_FW &= ~1u;
    CAN_FSCFG |= 1;
    CAN_FMCFG &= ~1u;
    CAN_FAFIFO &= ~1u;
    CAN_F0DATA0 = 0x3a1u << 21;
    CAN_F0DATA1 = 0x7ffu << 21 | 1 << 2 | 1 << 1;
    CAN_FW |= 1;
    CAN_FCTL &= ~1u;
    CAN_CTL &= ~1u;                             /* on the bus */
    while (CAN_STAT & 1) {
    }
    CAN_INTEN = 1 << 1;                         /* a frame in FIFO 0 */
    NVIC_ISER0 = 1 << CAN_RX0_IRQ;
#endif
    app_ok = program_whole();
    accepted_ms = now_ms;
    for (;;) {
        while (ring_out != ring_in) {
            byte_in(ring[ring_out % sizeof(ring)]);
            ring_out++;
        }
        idle();
        if (app_ok && !stay && state != WANT_LEN && state != WANT_DATA
            && now_ms - accepted_ms >= (spoken || !board.self_s || board.self_s == 0xff ? WAIT_MS : board.self_s * 1000u)) {
            start_program();
        }
    }
}

void fault(void)
{
    for (;;) {
    }
}

extern u32 _stack;
__attribute__((section(".vectors"), used)) void *const vectors[16 + 39] = {
    &_stack, reset, fault, fault, fault, fault, fault, 0, 0, 0, 0, fault, fault, 0, fault, systick,
#if !LINK_CAN
    [16 + 38] = usart1,
#else
    [16 + CAN_RX0_IRQ] = can_rx0,
#endif
};

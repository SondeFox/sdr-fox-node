// SPDX-License-Identifier: Apache-2.0
#include "hw.h"

#include <string.h>

extern const uint32_t __isr_vector[];

// ------------------------------------------------------------ boot record

#define FAULT_MAGIC 0xF0C5FA17u
#define CRASH_LIMIT 3 // consecutive fault restarts before staying in the bootloader

typedef struct {
    uint32_t magic;
    uint32_t kind, pc, lr, cfsr;
    uint32_t crashes;
    uint32_t check;
} fault_record_t;

// Survives a soft reset unless the bootloader reuses this RAM, which the
// magic and check word detect.
static fault_record_t s_fault __attribute__((section(".noinit")));
static hw_boot_info_t s_boot;

static uint32_t fault_check(const fault_record_t *f)
{
    return f->magic ^ f->kind ^ f->pc ^ f->lr ^ f->cfsr ^ f->crashes ^ 0x5A5A5A5Au;
}

static bool fault_ok(const fault_record_t *f)
{
    return f->magic == FAULT_MAGIC && f->check == fault_check(f);
}

// Called from the fault handlers and the watchdog with interrupts masked.
void hw_fault_record(uint32_t kind, const uint32_t *frame) __attribute__((noreturn, used));
void hw_fault_record(uint32_t kind, const uint32_t *frame)
{
    uint32_t crashes = NRF_POWER->GPREGRET2;
    if (fault_ok(&s_fault) && s_fault.crashes > crashes) {
        crashes = s_fault.crashes;
    }
    crashes = crashes < 255 ? crashes + 1 : 255;
    s_fault.magic = FAULT_MAGIC;
    s_fault.kind = kind;
    s_fault.pc = frame ? frame[6] : 0;
    s_fault.lr = frame ? frame[5] : 0;
    s_fault.cfsr = SCB->CFSR;
    s_fault.crashes = crashes;
    s_fault.check = fault_check(&s_fault);
    // Repeated faults: stay in the bootloader so the board can be reflashed
    // without touching it. The count starts again from zero there, or the
    // next boot (after a reflash, or the bootloader's timeout) would divert
    // straight back; the fault itself stays recorded for that boot's log.
    if (crashes >= CRASH_LIMIT) {
        s_fault.crashes = 0;
        s_fault.check = fault_check(&s_fault);
        NRF_POWER->GPREGRET2 = 0;
        NRF_POWER->GPREGRET = BOOT_MAGIC_UF2;
    } else {
        NRF_POWER->GPREGRET2 = crashes;
        NRF_POWER->GPREGRET = 0;
    }
    __DSB();
    NVIC_SystemReset();
    for (;;) {
    }
}

#define FAULT_ENTRY(name, kind)                                                     \
    __attribute__((naked)) void name(void)                                          \
    {                                                                               \
        __asm volatile("cpsid i\n"                                                  \
                       "tst lr, #4\n"                                               \
                       "ite eq\n"                                                   \
                       "mrseq r1, msp\n"                                            \
                       "mrsne r1, psp\n"                                            \
                       "movs r0, #" #kind "\n"                                      \
                       "b hw_fault_record\n");                                      \
    }

FAULT_ENTRY(HardFault_Handler, 1)
FAULT_ENTRY(MemoryManagement_Handler, 2)
FAULT_ENTRY(BusFault_Handler, 3)
FAULT_ENTRY(UsageFault_Handler, 4)

const hw_boot_info_t *hw_boot_info(void) { return &s_boot; }

const char *hw_reset_reason(void)
{
    const uint32_t r = s_boot.resetreas;
    if (s_boot.fault_valid) {
        switch (s_boot.fault_kind) {
        case 1: return "hard fault";
        case 2: return "memory fault";
        case 3: return "bus fault";
        case 4: return "usage fault";
        case 5: return "watchdog (main loop stalled)";
        default: return "fault";
        }
    }
    if (r & POWER_RESETREAS_LOCKUP_Msk) return "CPU lockup";
    if (r & POWER_RESETREAS_DOG_Msk) return "hardware watchdog";
    if (r & POWER_RESETREAS_SREQ_Msk) return "software restart";
    if (r & POWER_RESETREAS_RESETPIN_Msk) return "reset pin";
    if (r & POWER_RESETREAS_OFF_Msk) return "button (woken from power off)";
    if (r & POWER_RESETREAS_VBUS_Msk) return "USB power";
    if (r == 0) return "power on";
    return "other";
}

void hw_mark_healthy(void)
{
    NRF_POWER->GPREGRET2 = 0;
    s_fault.magic = 0;
    s_boot.crashes = 0;
}

static void boot_record(void)
{
    s_boot.resetreas = NRF_POWER->RESETREAS;
    NRF_POWER->RESETREAS = 0xFFFFFFFFu; // write 1 to clear
    uint32_t crashes = NRF_POWER->GPREGRET2;
    const bool soft = (s_boot.resetreas & POWER_RESETREAS_SREQ_Msk) != 0;
    if (fault_ok(&s_fault) && soft) {
        s_boot.fault_valid = true;
        s_boot.fault_kind = s_fault.kind;
        s_boot.fault_pc = s_fault.pc;
        s_boot.fault_lr = s_fault.lr;
        s_boot.fault_cfsr = s_fault.cfsr;
        if (s_fault.crashes > crashes) {
            crashes = s_fault.crashes;
        }
    }
    if (s_boot.resetreas & POWER_RESETREAS_LOCKUP_Msk) {
        ++crashes; // a fault inside a fault handler: no record was written
    }
    if (s_boot.resetreas == 0) {
        crashes = 0; // power on or brown-out: start counting afresh
    }
    if (crashes >= CRASH_LIMIT) {
        // The fault path normally does this itself; this catches lockups.
        s_fault.magic = 0;
        NRF_POWER->GPREGRET2 = 0;
        NRF_POWER->GPREGRET = BOOT_MAGIC_UF2;
        NVIC_SystemReset();
    }
    NRF_POWER->GPREGRET2 = crashes;
    s_boot.crashes = (uint8_t)crashes;
    s_fault.magic = 0; // consumed
}

// ------------------------------------------------------------------ time

// Milliseconds come from RTC2 (32.768 kHz, keeps counting while the CPU
// sleeps in WFI; SysTick does not, so it cannot be the time base here).
static volatile uint32_t s_rtc_wraps; // 24-bit COUNTER overflows, every 512 s

uint32_t hw_ms(void)
{
    uint32_t w, c;
    do {
        w = s_rtc_wraps;
        c = NRF_RTC2->COUNTER;
        if (NRF_RTC2->EVENTS_OVRFLW && c < 0x800000u) {
            ++w; // wrapped, interrupt not taken yet (interrupts masked here)
        }
    } while (w != s_rtc_wraps && !(NRF_RTC2->EVENTS_OVRFLW));
    const uint64_t ticks = ((uint64_t)w << 24) | c;
    return (uint32_t)((ticks * 1000u) >> 15);
}

uint32_t hw_us(void)
{
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    NRF_TIMER2->TASKS_CAPTURE[0] = 1;
    const uint32_t v = NRF_TIMER2->CC[0];
    __set_PRIMASK(primask);
    return v;
}

void hw_delay_us(uint32_t us)
{
    const uint32_t t0 = hw_us();
    while (hw_us() - t0 < us) {
    }
}

// RTC1 TICK at ~1 kHz: wakes the main loop from WFI (nothing to do here).
void RTC1_IRQHandler(void)
{
    NRF_RTC1->EVENTS_TICK = 0;
}

// --------------------------------------------------------------- watchdog

static volatile uint32_t s_fed; // RTC2 COUNTER at the last feed

void hw_watchdog_feed(void)
{
    s_fed = NRF_RTC2->COUNTER;
    // A hardware WDT started by a previous firmware keeps running through
    // soft resets; feed whatever reload registers it enabled.
    if (NRF_WDT->RUNSTATUS) {
        for (int i = 0; i < 8; ++i) {
            if (NRF_WDT->RREN & (1u << i)) NRF_WDT->RR[i] = WDT_RR_RR_Reload;
        }
    }
}

void RTC2_IRQHandler(void)
{
    if (NRF_RTC2->EVENTS_OVRFLW) {
        NRF_RTC2->EVENTS_OVRFLW = 0;
        ++s_rtc_wraps;
    }
    if (!NRF_RTC2->EVENTS_COMPARE[0]) {
        return;
    }
    NRF_RTC2->EVENTS_COMPARE[0] = 0;
    const uint32_t now = NRF_RTC2->COUNTER;
    NRF_RTC2->CC[0] = (now + 8192u) & 0xFFFFFFu; // every 250 ms
    if (((now - s_fed) & 0xFFFFFFu) > (uint32_t)WATCHDOG_MS * 32768u / 1000u) {
        __disable_irq();
        hw_fault_record(5, NULL);
    }
}

// ------------------------------------------------------------------ GPIO

void gpio_out(uint32_t pin, bool level)
{
    NRF_GPIO_Type *p = gpio_port(pin);
    const uint32_t bit = 1u << (pin & 31);
    if (level) p->OUTSET = bit; else p->OUTCLR = bit;
    p->PIN_CNF[pin & 31] = (GPIO_PIN_CNF_DIR_Output << GPIO_PIN_CNF_DIR_Pos) |
                           (GPIO_PIN_CNF_INPUT_Disconnect << GPIO_PIN_CNF_INPUT_Pos);
}

void gpio_set(uint32_t pin, bool level)
{
    NRF_GPIO_Type *p = gpio_port(pin);
    const uint32_t bit = 1u << (pin & 31);
    if (level) p->OUTSET = bit; else p->OUTCLR = bit;
}

void gpio_in(uint32_t pin, uint32_t pull)
{
    gpio_port(pin)->PIN_CNF[pin & 31] = (GPIO_PIN_CNF_DIR_Input << GPIO_PIN_CNF_DIR_Pos) |
                                        (GPIO_PIN_CNF_INPUT_Connect << GPIO_PIN_CNF_INPUT_Pos) |
                                        (pull << GPIO_PIN_CNF_PULL_Pos);
}

void gpio_off(uint32_t pin)
{
    gpio_port(pin)->PIN_CNF[pin & 31] = (GPIO_PIN_CNF_DIR_Input << GPIO_PIN_CNF_DIR_Pos) |
                                        (GPIO_PIN_CNF_INPUT_Disconnect << GPIO_PIN_CNF_INPUT_Pos);
}

bool gpio_get(uint32_t pin)
{
    return (gpio_port(pin)->IN >> (pin & 31)) & 1u;
}

// ------------------------------------------------------------- identity

uint64_t hw_device_id(void)
{
    return ((uint64_t)NRF_FICR->DEVICEID[1] << 32) | NRF_FICR->DEVICEID[0];
}

void hw_mac(uint8_t mac[6])
{
    const uint64_t id = hw_device_id();
    mac[0] = 0x02; // locally administered, unicast
    for (int i = 1; i < 6; ++i) {
        mac[i] = (uint8_t)(id >> (8 * (i - 1)));
    }
}

// ------------------------------------------------------------------ init

static void stop_bootloader_leftovers(void)
{
    // The bootloader jumps here with whatever it was using still set up.
    for (int i = 0; i < 8; ++i) {
        NVIC->ICER[i] = 0xFFFFFFFFu;
        NVIC->ICPR[i] = 0xFFFFFFFFu;
    }
    SysTick->CTRL = 0;
    // Every peripheral whose vector this firmware enables starts with its
    // interrupts and events off: an enable left by the bootloader would
    // otherwise storm the vector.
    NRF_CLOCK->INTENCLR = 0xFFFFFFFFu;
    NRF_RTC1->TASKS_STOP = 1;
    NRF_RTC1->INTENCLR = 0xFFFFFFFFu;
    NRF_RTC1->EVTENCLR = 0xFFFFFFFFu;
    NRF_RTC2->TASKS_STOP = 1;
    NRF_RTC2->INTENCLR = 0xFFFFFFFFu;
    NRF_RTC2->EVTENCLR = 0xFFFFFFFFu;
    NRF_RTC2->EVENTS_COMPARE[0] = 0;
    NRF_RTC2->EVENTS_OVRFLW = 0;
    NRF_TIMER1->TASKS_STOP = 1;
    NRF_TIMER1->INTENCLR = 0xFFFFFFFFu;
    NRF_TIMER1->EVENTS_COMPARE[0] = 0;
    NRF_TIMER2->TASKS_STOP = 1;
    NRF_TIMER2->INTENCLR = 0xFFFFFFFFu;
    NRF_SPIM3->INTENCLR = 0xFFFFFFFFu;
    NRF_EGU0->INTENCLR = 0xFFFFFFFFu;
    NRF_UARTE0->ENABLE = 0;
    NRF_USBD->INTENCLR = 0xFFFFFFFFu;
    NRF_USBD->USBPULLUP = 0; // TinyUSB brings USB up from a clean state
    NRF_USBD->ENABLE = 0;
    NRF_POWER->INTENCLR = 0xFFFFFFFFu;
}

void hw_init(void)
{
    SCB->VTOR = (uint32_t)__isr_vector;
    // Instruction cache: off after reset, and code runs from flash with wait
    // states without it (the conversion loop measured ~2x slower).
    NRF_NVMC->ICACHECNF = NVMC_ICACHECNF_CACHEEN_Enabled << NVMC_ICACHECNF_CACHEEN_Pos;
    stop_bootloader_leftovers();
    __enable_irq();
    boot_record();

    // 64 MHz crystal: USB needs it, and it clocks the sample-rate timer.
    NRF_CLOCK->EVENTS_HFCLKSTARTED = 0;
    NRF_CLOCK->TASKS_HFCLKSTART = 1;
    for (uint32_t i = 0; i < 2000000u && !NRF_CLOCK->EVENTS_HFCLKSTARTED; ++i) {
    }
    // 32.768 kHz crystal (Meshtastic USE_LFXO), falling back to the RC.
    // Every wait is bounded: nothing watches the board yet.
    NRF_CLOCK->TASKS_LFCLKSTOP = 1;
    for (uint32_t i = 0; i < 1000000u && (NRF_CLOCK->LFCLKSTAT & CLOCK_LFCLKSTAT_STATE_Msk); ++i) {
    }
    NRF_CLOCK->LFCLKSRC = CLOCK_LFCLKSRC_SRC_Xtal << CLOCK_LFCLKSRC_SRC_Pos;
    NRF_CLOCK->EVENTS_LFCLKSTARTED = 0;
    NRF_CLOCK->TASKS_LFCLKSTART = 1;
    for (uint32_t i = 0; i < 16000000u && !NRF_CLOCK->EVENTS_LFCLKSTARTED; ++i) { // ~1 s
    }
    if (!NRF_CLOCK->EVENTS_LFCLKSTARTED) {
        NRF_CLOCK->TASKS_LFCLKSTOP = 1;
        for (uint32_t i = 0; i < 1000000u && (NRF_CLOCK->LFCLKSTAT & CLOCK_LFCLKSTAT_STATE_Msk); ++i) {
        }
        NRF_CLOCK->LFCLKSRC = CLOCK_LFCLKSRC_SRC_RC << CLOCK_LFCLKSRC_SRC_Pos;
        NRF_CLOCK->EVENTS_LFCLKSTARTED = 0;
        NRF_CLOCK->TASKS_LFCLKSTART = 1;
        for (uint32_t i = 0; i < 4000000u && !NRF_CLOCK->EVENTS_LFCLKSTARTED; ++i) {
        }
    }
    NRF_CLOCK->EVENTS_LFCLKSTARTED = 0;
    NRF_CLOCK->EVENTS_HFCLKSTARTED = 0;

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    // TIMER2: free-running 32-bit microsecond counter.
    NRF_TIMER2->TASKS_STOP = 1;
    NRF_TIMER2->TASKS_CLEAR = 1;
    NRF_TIMER2->MODE = TIMER_MODE_MODE_Timer;
    NRF_TIMER2->BITMODE = TIMER_BITMODE_BITMODE_32Bit;
    NRF_TIMER2->PRESCALER = 4; // 16 MHz / 2^4
    NRF_TIMER2->INTENCLR = 0xFFFFFFFFu;
    NRF_TIMER2->SHORTS = 0;
    NRF_TIMER2->TASKS_START = 1;

    // RTC1: ~1 ms wake-up tick for the main loop (32768 / 33 = 993 Hz).
    NRF_RTC1->TASKS_STOP = 1;
    NRF_RTC1->TASKS_CLEAR = 1;
    NRF_RTC1->PRESCALER = 32;
    NRF_RTC1->EVTENSET = RTC_EVTEN_TICK_Msk;
    NRF_RTC1->INTENSET = RTC_INTENSET_TICK_Msk;
    NVIC_SetPriority(RTC1_IRQn, IRQ_PRIO_TICK);
    NVIC_ClearPendingIRQ(RTC1_IRQn);
    NVIC_EnableIRQ(RTC1_IRQn);
    NRF_RTC1->TASKS_START = 1;

    // RTC2: the millisecond clock and the watchdog check every 250 ms.
    NRF_RTC2->TASKS_STOP = 1;
    NRF_RTC2->TASKS_CLEAR = 1;
    NRF_RTC2->PRESCALER = 0;
    NRF_RTC2->CC[0] = 8192;
    NRF_RTC2->EVTENSET = RTC_EVTEN_COMPARE0_Msk | RTC_EVTEN_OVRFLW_Msk;
    NRF_RTC2->INTENSET = RTC_INTENSET_COMPARE0_Msk | RTC_INTENSET_OVRFLW_Msk;
    hw_watchdog_feed();
    NVIC_SetPriority(RTC2_IRQn, IRQ_PRIO_WATCHDOG);
    NVIC_ClearPendingIRQ(RTC2_IRQn);
    NVIC_EnableIRQ(RTC2_IRQn);
    NRF_RTC2->TASKS_START = 1;
}

void hw_restart(uint8_t boot_magic)
{
    __disable_irq();
    NRF_POWER->GPREGRET = boot_magic;
    __DSB();
    NVIC_SystemReset();
    for (;;) {
    }
}

void hw_power_off(uint32_t wake_pin)
{
    __disable_irq();
    NRF_POWER->GPREGRET = 0; // the bootloader starts the app as usual on wake-up
    gpio_port(wake_pin)->PIN_CNF[wake_pin & 31] =
        (GPIO_PIN_CNF_DIR_Input << GPIO_PIN_CNF_DIR_Pos) |
        (GPIO_PIN_CNF_INPUT_Connect << GPIO_PIN_CNF_INPUT_Pos) |
        (GPIO_PIN_CNF_PULL_Pulldown << GPIO_PIN_CNF_PULL_Pos) |
        (GPIO_PIN_CNF_SENSE_High << GPIO_PIN_CNF_SENSE_Pos);
    NRF_P0->LATCH = 0xFFFFFFFFu; // write-1-to-clear
    NRF_P1->LATCH = 0xFFFFFFFFu;
    __DSB();
    NRF_POWER->SYSTEMOFF = POWER_SYSTEMOFF_SYSTEMOFF_Enter;
    __DSB();
    for (;;) {
    }
}

// Hardware RNG (lwIP: TCP initial sequence numbers, mDNS probe jitter).
uint32_t hw_rand(void)
{
    uint32_t v = 0;
    NRF_RNG->CONFIG = RNG_CONFIG_DERCEN_Enabled << RNG_CONFIG_DERCEN_Pos;
    NRF_RNG->TASKS_START = 1;
    for (int i = 0; i < 4; ++i) {
        NRF_RNG->EVENTS_VALRDY = 0;
        while (!NRF_RNG->EVENTS_VALRDY) {
        }
        v = (v << 8) | NRF_RNG->VALUE;
    }
    NRF_RNG->TASKS_STOP = 1;
    return v;
}

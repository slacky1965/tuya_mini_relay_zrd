#include "app_main.h"

// This REF get from https://github.com/esphome/esphome/blob/dev/esphome/components/bl0942/bl0942.h
#define BL0942_POWER_REF        596
#define BL0942_VOLTAGE_REF      15873.35944299
#define BL0942_CURRENT_REF      251213.46469622
#define BL0942_ENERGY_REF       3304.61127328

#define ID_ENERGY               0x0FED1410
#define TOP_MASK                0xFFFFFFFF
#define PROTECT_VOLTAGE         0x01
#define PROTECT_CURRENT         0x02
#define PROTECT_POWER           0x04
#define PROTECT_VOLTAGE_SAVE    0x08

static uint8_t  pkt_out[2] = {0x58, 0xAA};
static uint8_t  pkt_in[PKT_SIZE] = {0};
static uint16_t current, current_prot[4], voltage, voltage_prot[4], freq;
static int16_t  power, power_prot[4];
static uint64_t cur_sum_delivered;
static uint32_t new_energy, old_energy = 0;
static uint8_t  default_energy_cons = false;
static uint8_t  first_start = true;
static bool     new_energy_save = false;
static uint8_t  protect_on = 0;
static uint8_t  onoff_state = 0;
static energy_cons_t energy_cons = {0};

ev_timer_event_t *timerAutoRestartEvt = NULL;

/*
 * Fast mains loss detection.
 *
 * The relay is often powered through a wall switch: a short power cut (push
 * button, quick switch flick) is expected to apply Power-on behavior, e.g.
 * toggle the relay. But the module keeps running on its supply capacitors for
 * a while, so short cuts never cause a reboot and are silently ignored.
 *
 * The BL0942 stays powered as well, so between the regular full measurement
 * packets (once per second) its instantaneous voltage waveform (V_WAVE) is
 * polled continuously (~15ms per sample at 4800 baud).
 *
 * A single low sample proves nothing: a sine is close to zero near each zero
 * crossing. But it stays below 1/8 of its peak only within +/-0.4ms of a zero
 * crossing, i.e. at one single position (phase) in each half period. So mains
 * is declared lost only when low samples were taken at clearly different
 * phases of the half period (spread >= MAINS_CUT_PHASE_SPREAD_US). The request
 * timing is dithered so that consecutive samples land at different phases.
 *
 * Disabled by default (attribute ZCL_ATTRID_CUSTOM_POWER_CUT_DETECT): when off,
 * only the regular full measurement packets are requested, as before.
 */
#define BL0942_CMD_READ             0x58
#define BL0942_REG_V_WAVE           0x02
#define BL0942_VWAVE_RESP_LEN       4                   /* 3 data bytes + checksum */
#define FULL_PKT_PERIOD_US          (1000 * 1000)       /* regular measurements    */
#define FULL_PKT_TIMEOUT_US         (150 * 1000)
#define VWAVE_TIMEOUT_US            (40 * 1000)
#define VWAVE_DITHER_STEPS          5                   /* extra delay 0..4 ms     */
#define VWAVE_DITHER_STEP           2
#define MAINS_ARM_VOLTAGE           15000               /* 150.00V RMS             */
#define MAINS_PEAK_BUCKET           64                  /* samples per peak bucket */
#define MAINS_CUT_MIN_SAMPLES       3                   /* low samples in a row    */
#define MAINS_CUT_PHASE_SPREAD_US   2500                /* sine: < 1ms if present  */
#define MAINS_HIGH_RUN_BACK         2                   /* impossible without mains */
#define MAINS_HALF_PERIOD_50HZ_US   10000

typedef enum {
    UART_REQ_NONE = 0,
    UART_REQ_FULL,
    UART_REQ_VWAVE,
} uart_req_t;

typedef enum {
    MAINS_UNKNOWN = 0,
    MAINS_PRESENT,
    MAINS_CUT,
} mains_state_t;

static uint8_t       pkt_vwave[2] = {BL0942_CMD_READ, BL0942_REG_V_WAVE};
static uart_req_t    uart_req = UART_REQ_NONE;
static uint32_t      uart_req_tick = 0;
static uint32_t      full_pkt_tick = 0;
static uint32_t      vwave_done_tick = 0;
static uint8_t       vwave_dither = 0;
static mains_state_t mains_state = MAINS_UNKNOWN;
static uint32_t      mains_peak_cur = 0, mains_peak_prev = 0;
static uint8_t       mains_peak_samples = 0;
static bool          mains_peak_ready = false;
static uint8_t       mains_low_run = 0, mains_high_run = 0;
/* phase of the samples within the mains half period (wrap-safe accumulator) */
static uint32_t      phase_last_tick = 0;
static uint32_t      phase_acc_us = 0;
static bool          phase_valid = false;
static uint32_t      low_phase0 = 0;
static int32_t       low_rel_min = 0, low_rel_max = 0;

#if UART_PRINTF_MODE && DEBUG_PACKAGE
void static print_package(uint8_t *head, uint8_t *buff, size_t len) {

    uint8_t ch;

    if (len) {
        printf("%s. len: %d, data: 0x", head, len);

        for (int i = 0; i < len; i++) {
            ch = buff[i];
            if (ch < 0x10) {
                printf("0%x", ch);
            } else {
                printf("%x", ch);
            }
        }
    } else {
        printf("%s. len: %d", head, len);
    }
    printf("\r\n");

}
#endif


static uint8_t checksum(uint8_t *data, uint16_t length) {

    uint8_t crc8 = 0;

    for(uint8_t i = 0; i < (length - 1); i++) {
        crc8 += data[i];
    }

    crc8 += 0x58;

    return ~crc8;
}

static void send_uart_commandCb(void *args) {

    uint8_t buff_len = sizeof(pkt_out), len = 0;

    flush_ring_buff();

    /* three attempts to write to uart */
    for (uint8_t attempt = 0; attempt < 3; attempt++) {
        len = write_bytes_to_uart(pkt_out, buff_len);
        if (len == buff_len) {
            break;
        } else {
            len = 0;
        }
#if UART_PRINTF_MODE
        printf("Attempt to send data to uart: %d\r\n", attempt+1);
#endif
        sleep_ms(50);
    }

#if UART_PRINTF_MODE && DEBUG_PACKAGE
    if (len == 0) {
        uint8_t head[] = "write to uart error";
        print_package(head, pkt_out, buff_len);
    } else {
        uint8_t head[] = "write to uart";
        print_package(head, pkt_out, len);
    }
#endif

//    return len;
}

static void clear_user_data(uint32_t flash_addr) {

    uint32_t flash_data_size = flash_addr + USER_DATA_SIZE;

    while(flash_addr < flash_data_size) {
        flash_erase_sector(flash_addr);
        flash_addr += FLASH_SECTOR_SIZE;
    }
}

static void energy_saveCb(void *args) {

    light_blink_start(1, 250, 250);

    if (default_energy_cons) {
        energy_cons.crc = checksum((uint8_t*)&(energy_cons), sizeof(energy_cons_t));
        flash_erase(energy_cons.flash_addr_start);
        flash_write(energy_cons.flash_addr_start, sizeof(energy_cons_t), (uint8_t*)&(energy_cons));
        default_energy_cons = false;
#if UART_PRINTF_MODE && DEBUG_SAVE
        printf("Save energy_cons to flash address - 0x%x\r\n", energy_cons.flash_addr_start);
#endif /* UART_PRINTF_MODE */
    } else {
        energy_cons.flash_addr_start += FLASH_PAGE_SIZE;
        if (energy_cons.flash_addr_start == END_USER_DATA) {
            energy_cons.flash_addr_start = BEGIN_USER_DATA;
        }
        if (energy_cons.flash_addr_start % FLASH_SECTOR_SIZE == 0) {
            flash_erase(energy_cons.flash_addr_start);
        }
        energy_cons.top++;
        energy_cons.top &= TOP_MASK;
        energy_cons.crc = checksum((uint8_t*)&(energy_cons), sizeof(energy_cons_t));
        flash_write(energy_cons.flash_addr_start, sizeof(energy_cons_t), (uint8_t*)&(energy_cons));
#if UART_PRINTF_MODE && DEBUG_SAVE
        printf("Save energy_cons to flash address - 0x%x\r\n", energy_cons.flash_addr_start);
#endif /* UART_PRINTF_MODE */

    }

    new_energy_save = false;
}


static void init_default_energy_cons() {
    clear_user_data(BEGIN_USER_DATA);
    memset(&energy_cons, 0, sizeof(energy_cons_t));
    energy_cons.id = ID_ENERGY;
    energy_cons.flash_addr_start = BEGIN_USER_DATA;
    energy_cons.flash_addr_end = END_USER_DATA;
    g_zcl_seAttrs.cur_sum_delivered = 0;
    default_energy_cons = true;
    energy_saveCb(NULL);
}

static int32_t auto_restartCb(void *args) {

    uint8_t i = 0;

    if (protect_on & (PROTECT_VOLTAGE | PROTECT_CURRENT | PROTECT_POWER)) {
        if (get_relay_status(i)) cmdOnOff_off(dev_relay.unit_relay[i].ep);
        return 0;
    }

    if (relay_settings.auto_restart && ((protect_on & PROTECT_VOLTAGE) || (protect_on & PROTECT_VOLTAGE_SAVE)) &&
            !(protect_on & PROTECT_CURRENT) && !(protect_on & PROTECT_POWER) && onoff_state) {
        cmdOnOff_on(dev_relay.unit_relay[i].ep);
    }

    timerAutoRestartEvt = NULL;
    return -1;
}

void clear_auto_restart() {

    protect_on = 0;

    if (timerAutoRestartEvt) TL_ZB_TIMER_CANCEL(&timerAutoRestartEvt);

}

static uint32_t mains_half_period_us(void) {
    /* freq is in 0.01Hz, fall back to 50Hz if not measured or implausible */
    if (freq >= 4500 && freq <= 6500) {
        return 50000000UL / freq;
    }
    return MAINS_HALF_PERIOD_50HZ_US;
}

/* Phase (us) within the mains half period of a sample requested at tick */
static uint32_t sample_phase_us(uint32_t tick) {
    uint32_t half = mains_half_period_us();

    if (!phase_valid) {
        phase_acc_us = 0;
        phase_valid = true;
    } else {
        uint32_t delta_us = (uint32_t)(tick - phase_last_tick) / CLOCK_16M_SYS_TIMER_CLK_1US;
        phase_acc_us = (phase_acc_us + (delta_us % half)) % half;
    }
    phase_last_tick = tick;
    return phase_acc_us;
}

static void mains_sample_invalid(void) {
    mains_low_run = 0;
    mains_high_run = 0;
}

static void mains_sample(uint32_t amplitude, uint32_t phase) {

    if (mains_state != MAINS_CUT) {
        /* Track the waveform peak over two buckets (~1s each) */
        if (amplitude > mains_peak_cur) mains_peak_cur = amplitude;
        if (++mains_peak_samples >= MAINS_PEAK_BUCKET) {
            mains_peak_prev = mains_peak_cur;
            mains_peak_cur = 0;
            mains_peak_samples = 0;
            mains_peak_ready = true;
        }
    }

    uint32_t peak = mains_peak_cur > mains_peak_prev ? mains_peak_cur : mains_peak_prev;
    if (!mains_peak_ready || peak == 0) return;

    switch (mains_state) {
        case MAINS_UNKNOWN:
            /* Arm only once a normal mains voltage has been measured */
            if (voltage >= MAINS_ARM_VOLTAGE) {
                mains_state = MAINS_PRESENT;
                mains_low_run = 0;
            }
            break;

        case MAINS_PRESENT:
            if (amplitude >= peak / 8) {
                mains_low_run = 0;
                break;
            }
            if (mains_low_run == 0) {
                low_phase0 = phase;
                low_rel_min = low_rel_max = 0;
            } else {
                /* phase relative to the first low sample, in (-half/2, half/2] */
                int32_t half = (int32_t)mains_half_period_us();
                int32_t rel = (int32_t)phase - (int32_t)low_phase0;
                while (rel > half / 2) rel -= half;
                while (rel <= -half / 2) rel += half;
                if (rel < low_rel_min) low_rel_min = rel;
                if (rel > low_rel_max) low_rel_max = rel;
            }
            if (mains_low_run < 0xFF) mains_low_run++;
            if (mains_low_run >= MAINS_CUT_MIN_SAMPLES &&
                    (low_rel_max - low_rel_min) >= MAINS_CUT_PHASE_SPREAD_US) {
                mains_state = MAINS_CUT;
                mains_high_run = 0;
                relay_mains_cut(0);
            }
            break;

        case MAINS_CUT:
            /* A sample above peak/4 cannot happen without mains (noise is far
             * lower), so high samples need not be consecutive: a sine near
             * its zero crossings would otherwise delay the detection. */
            if (amplitude >= peak / 4) {
                if (++mains_high_run >= MAINS_HIGH_RUN_BACK) {
                    mains_state = MAINS_PRESENT;
                    mains_low_run = 0;
                    relay_mains_restored(0);
                }
            }
            break;

        default:
            break;
    }
}

static void vwave_handler(void) {

    uint8_t resp[BL0942_VWAVE_RESP_LEN];

    if (get_queue_len_ring_buff() < BL0942_VWAVE_RESP_LEN) return;

    read_bytes_from_buff(resp, BL0942_VWAVE_RESP_LEN);
    uart_req = UART_REQ_NONE;
    vwave_done_tick = clock_time();
    vwave_dither = (vwave_dither + VWAVE_DITHER_STEP) % VWAVE_DITHER_STEPS;

    uint8_t crc = ~(uint8_t)(BL0942_CMD_READ + BL0942_REG_V_WAVE + resp[0] + resp[1] + resp[2]);
    if (crc != resp[3]) {
        mains_sample_invalid();
        return;
    }

    /* 20-bit signed waveform sample, low byte first */
    int32_t v = (int32_t)(resp[0] | ((uint32_t)resp[1] << 8) | ((uint32_t)resp[2] << 16)) & 0xFFFFF;
    if (v & 0x80000) v -= 0x100000;
    if (v < 0) v = -v;

    /* The sample is latched when the request reaches the BL0942: a constant
     * offset from the request tick, irrelevant for phase differences. */
    mains_sample((uint32_t)v, sample_phase_us(uart_req_tick));
}

static void mains_detect_reset(void) {
    mains_state = MAINS_UNKNOWN;
    mains_peak_cur = mains_peak_prev = 0;
    mains_peak_samples = 0;
    mains_peak_ready = false;
    mains_low_run = mains_high_run = 0;
    phase_valid = false;
}

static void monitoring_poll(void) {

    if (uart_req != UART_REQ_NONE) {
        uint32_t timeout = (uart_req == UART_REQ_FULL) ? FULL_PKT_TIMEOUT_US : VWAVE_TIMEOUT_US;
        if (!clock_time_exceed(uart_req_tick, timeout)) {
            return;
        }
        if (uart_req == UART_REQ_VWAVE) mains_sample_invalid();
        uart_req = UART_REQ_NONE;
        vwave_done_tick = clock_time();
    }

    if (clock_time_exceed(full_pkt_tick, FULL_PKT_PERIOD_US)) {
        full_pkt_tick = clock_time();
        uart_req = UART_REQ_FULL;
        uart_req_tick = clock_time();
        send_uart_commandCb(NULL);
        return;
    }

    if (power_cut_detect != POWER_CUT_DETECT_ON) {
        if (mains_state != MAINS_UNKNOWN) mains_detect_reset();
        return;
    }

    /* Dithered pause between waveform requests, to vary the sampled phase */
    if (!clock_time_exceed(vwave_done_tick, vwave_dither * 1000)) {
        return;
    }

    flush_ring_buff();
    if (write_bytes_to_uart(pkt_vwave, sizeof(pkt_vwave)) == sizeof(pkt_vwave)) {
        uart_req = UART_REQ_VWAVE;
        uart_req_tick = clock_time();
    }
}

int32_t app_monitoringCb(void *arg) {

    monitoring_poll();

    /* returning a positive value sets the next timer period */
    return (power_cut_detect == POWER_CUT_DETECT_ON) ? MONITORING_TICK_MS : MONITORING_IDLE_TICK_MS;
}

void monitoring_handler() {

    size_t load_size = 0;
    uint8_t ch, complete = false;
    int32_t pw;
    uint8_t i = 0;

    app_monitoring_t *pkt = (app_monitoring_t*)pkt_in;

    if (uart_req == UART_REQ_VWAVE) {
        vwave_handler();
        return;
    }

    if (uart_req != UART_REQ_FULL) {
        return;
    }

    memset(pkt_in, 0, PKT_SIZE);

    if (available_ring_buff()) {
        load_size = 0;

        while (available_ring_buff() && load_size < DATA_MAX_LEN) {

            ch = read_byte_from_ring_buff();

            if (load_size == 0) {
                if (ch != HEAD) {
                    continue;
                }
            }

            pkt_in[load_size++] = ch;

            if (load_size == 1) {

                load_size += read_bytes_from_buff(pkt_in+load_size, PKT_SIZE-load_size);

                if (load_size == PKT_SIZE) {
#if UART_PRINTF_MODE && DEBUG_PACKAGE
                    uint8_t head[] = "read from uart";
                    print_package(head, pkt_in, load_size);
#endif
                    complete = true;
                    break;
                } else {
                    load_size = 0;
                    continue;
                }
            }
        }

        if (complete) {
            uart_req = UART_REQ_NONE;
            if (checksum(pkt_in, PKT_SIZE) == pkt->crc) {
                current = (uint16_t)((float)(pkt->i_rms/BL0942_CURRENT_REF*100.0));
                voltage = (uint16_t)((float)(pkt->v_rms/BL0942_VOLTAGE_REF*100.0));
                if (pkt->watt & 0x800000) pw = (pkt->watt | 0xFF000000) * -1;
                else pw = pkt->watt;
                power = (uint16_t)((float)(pw/BL0942_POWER_REF*1.0));
                freq = (uint16_t)((float)(1000000.0/pkt->freq*100.0));
                new_energy = (uint32_t)((float)(pkt->cf_cnt/BL0942_ENERGY_REF*100.0));

                /* With the relay open the load is disconnected: the current and
                 * power read are only the meter offset (or the module's own
                 * supply), so report 0 and do not count energy. */
                if (!get_relay_status(i)) {
                    current = 0;
                    power = 0;
                    old_energy = new_energy;
                }

#if UART_PRINTF_MODE && DEBUG_MONITORING
                printf("current_adc: %d,%s current: %d\r\n", pkt->i_rms, pkt->i_rms > 9?"\t":"\t\t", current);
                printf("voltage_adc: %d,%s voltage: %d\r\n", pkt->v_rms, pkt->v_rms > 9?"\t":"\t\t", voltage);
                printf("power_adc:   %d,%s power:   %d, 0x%08x, 0x%04x\r\n", pkt->watt, (uint32_t)pkt->watt > 9?"\t":"\t\t", power, pkt->watt, power);
                printf("freq_adc:    %d,%s freq:    %d\r\n", pkt->freq, pkt->freq > 9?"\t":"\t\t", freq);
                printf("energy_adc:  %d,%s energy:  %d\r\n", pkt->cf_cnt, pkt->cf_cnt > 9?"\t":"\t\t", new_energy);
                printf("new_energy:  %d,%s old_en:  %d\r\n", new_energy, new_energy > 9?"\t":"\t\t", old_energy);
#endif
                if (first_start) {
#if UART_PRINTF_MODE && DEBUG_MONITORING
                    printf("first start\r\n");
#endif
                    first_start = false;
                    old_energy = new_energy;
                    for (uint8_t i = 0; i < 4; i++) {
                        current_prot[i] = current;
                        power_prot[i] = power;
                        voltage_prot[i] = voltage;
                    }
                    return;
                }

                zcl_setAttrVal(APP_ENDPOINT1, ZCL_CLUSTER_MS_ELECTRICAL_MEASUREMENT, ZCL_ATTRID_RMS_VOLTAGE, (uint8_t*)&voltage);
                zcl_setAttrVal(APP_ENDPOINT1, ZCL_CLUSTER_MS_ELECTRICAL_MEASUREMENT, ZCL_ATTRID_RMS_CURRENT, (uint8_t*)&current);
                zcl_setAttrVal(APP_ENDPOINT1, ZCL_CLUSTER_MS_ELECTRICAL_MEASUREMENT, ZCL_ATTRID_ACTIVE_POWER, (uint8_t*)&power);
                zcl_setAttrVal(APP_ENDPOINT1, ZCL_CLUSTER_MS_ELECTRICAL_MEASUREMENT, ZCL_ATTRID_AC_FREQUENCY, (uint8_t*)&freq);

                if (new_energy > old_energy) {
//                    printf("new_energy: %d > old_energy: %d\r\n", new_energy, old_energy);
                    cur_sum_delivered = energy_cons.energy + (new_energy - old_energy);
                    old_energy = new_energy;
                    energy_cons.energy = cur_sum_delivered;
                    energy_save();
                    zcl_setAttrVal(APP_ENDPOINT1, ZCL_CLUSTER_SE_METERING, ZCL_ATTRID_CURRENT_SUMMATION_DELIVERD, (uint8_t*)&cur_sum_delivered);
                }

                protect_on &= PROTECT_VOLTAGE_SAVE;

                if (relay_settings.current_max &&
                        current_prot[0] > relay_settings.current_max && current_prot[1] > relay_settings.current_max &&
                        current_prot[2] > relay_settings.current_max && current_prot[3] > relay_settings.current_max &&
                        current > relay_settings.current_max) {
//                    printf("current\r\n");
                    protect_on |= PROTECT_CURRENT;
                }

                if (relay_settings.power_max &&
                        power_prot[0] > relay_settings.power_max && power_prot[1] > relay_settings.power_max &&
                        power_prot[2] > relay_settings.power_max && power_prot[3] > relay_settings.power_max &&
                        power > relay_settings.power_max) {
//                    printf("power: %d, power_max: %d\r\n", power, relay_settings.power_max);
                    protect_on |= PROTECT_POWER;
                }

                if ((relay_settings.voltage_min &&
                        voltage_prot[0] < relay_settings.voltage_min && voltage_prot[1] < relay_settings.voltage_min &&
                        voltage_prot[2] < relay_settings.voltage_min && voltage_prot[3] < relay_settings.voltage_min &&
                        voltage < relay_settings.voltage_min) || (relay_settings.voltage_max &&
                        voltage_prot[0] > relay_settings.voltage_max && voltage_prot[1] > relay_settings.voltage_max &&
                        voltage_prot[2] > relay_settings.voltage_max && voltage_prot[3] > relay_settings.voltage_max &&
                        voltage > relay_settings.voltage_max)) {
//                    printf("voltage_prot: %d, voltage: %d\r\n", voltage_prot, voltage);
                    protect_on |= PROTECT_VOLTAGE | PROTECT_VOLTAGE_SAVE;
                }

//                printf("current_prot[0] - %d, current_prot[1] - %d, current_prot[2] - %d, current_prot[3] - %d\r\n", current_prot[0], current_prot[1], current_prot[2], current_prot[3]);
//                printf("power_prot[0]   - %d, power_prot[1]   - %d, power_prot[2]   - %d, power_prot[3]   - %d\r\n", power_prot[0], power_prot[1], power_prot[2], power_prot[3]);
//                printf("voltage_prot[0] - %d, voltage_prot[1] - %d, voltage_prot[2] - %d, voltage_prot[3] - %d\r\n\r\n", voltage_prot[0], voltage_prot[1], voltage_prot[2], voltage_prot[3]);

                for(uint8_t i = 0; i < 4; i++) {
                    if (i == 3) {
                        current_prot[i] = current;
                        power_prot[i] = power;
                        voltage_prot[i] = voltage;
                    } else {
                        current_prot[i] = current_prot[i+1];
                        power_prot[i] = power_prot[i+1];
                        voltage_prot[i] = voltage_prot[i+1];
                    }
                }

                if (relay_settings.protect_control && protect_on && relay_settings.status_onoff[i]) {
                    if (!timerAutoRestartEvt) {
                        onoff_state = relay_settings.status_onoff[i];
                        cmdOnOff_off(dev_relay.unit_relay[i].ep);
                        timerAutoRestartEvt = TL_ZB_TIMER_SCHEDULE(auto_restartCb, NULL, (relay_settings.time_reload * 1000));
                    }
                }
            }
        }
    }
}

void energy_restore() {

    energy_cons_t energy_curr, energy_next;
    uint8_t find_config = false;

    uint32_t flash_addr = BEGIN_USER_DATA;

    flash_read_page(flash_addr, sizeof(energy_cons_t), (uint8_t*)&energy_curr);

    if (energy_curr.id != ID_ENERGY || checksum((uint8_t*)&energy_curr, sizeof(energy_cons_t)) != energy_curr.crc) {
#if UART_PRINTF_MODE && DEBUG_SAVE
        printf("No saved energy_cons! Init.\r\n");
#endif /* UART_PRINTF_MODE */
        init_default_energy_cons();
        return;
    }

    flash_addr += FLASH_PAGE_SIZE;

    while(flash_addr < END_USER_DATA) {
        flash_read_page(flash_addr, sizeof(energy_cons_t), (uint8_t*)&energy_next);
        if (energy_next.id == ID_ENERGY && checksum((uint8_t*)&energy_next, sizeof(energy_cons_t)) == energy_next.crc) {
            if ((energy_curr.top + 1) == energy_next.top || (energy_curr.top == TOP_MASK && energy_next.top == 0)) {
                memcpy(&energy_curr, &energy_next, sizeof(energy_cons_t));
                flash_addr += FLASH_PAGE_SIZE;
                continue;
            }
            find_config = true;
            break;
        }
        find_config = true;
        break;
    }

    if (find_config) {
        memcpy(&energy_cons, &energy_curr, sizeof(energy_cons_t));
        energy_cons.flash_addr_start = flash_addr-FLASH_PAGE_SIZE;
        g_zcl_seAttrs.cur_sum_delivered = energy_cons.energy;
#if UART_PRINTF_MODE && DEBUG_SAVE
        printf("Read energy_cons from flash address - 0x%x\r\n", energy_cons.flash_addr_start);
#endif /* UART_PRINTF_MODE */
    } else {
#if UART_PRINTF_MODE && DEBUG_SAVE
        printf("No active saved energy_cons! Reinit.\r\n");
#endif /* UART_PRINTF_MODE */
        init_default_energy_cons();
    }

}

void energy_save() {

    new_energy_save = true;
}

int32_t energy_timerCb(void *args) {

    if (new_energy_save) {
        TL_SCHEDULE_TASK(energy_saveCb, NULL);
    }

    return 0;
}

void energy_remove() {

#if UART_PRINTF_MODE && DEBUG_SAVE
        printf("Energy removed\r\n");
#endif /* UART_PRINTF_MODE */

    init_default_energy_cons();
}

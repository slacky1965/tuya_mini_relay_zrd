#include "app_main.h"

relay_settings_t relay_settings;
dev_relay_t      dev_relay;

static uint8_t checksum(uint8_t *data, uint16_t length) {

    uint8_t crc8 = 0;

    for(uint8_t i = 0; i < (length - 1); i++) {
        crc8 += data[i];
    }

    return crc8;
}

static void check_first_start(uint8_t i) {

    switch(relay_settings.startUpOnOff[i]) {
        case ZCL_START_UP_ONOFF_SET_ONOFF_TO_PREVIOUS:
            if (relay_settings.status_onoff[i]) cmdOnOff_on(dev_relay.unit_relay[i].ep);
            else cmdOnOff_off(dev_relay.unit_relay[i].ep);
            break;
        case ZCL_START_UP_ONOFF_SET_ONOFF_TOGGLE:
            cmdOnOff_toggle(dev_relay.unit_relay[i].ep);
            break;
        case ZCL_START_UP_ONOFF_SET_ONOFF_TO_ON:
            cmdOnOff_on(dev_relay.unit_relay[i].ep);
            break;
        case ZCL_START_UP_ONOFF_SET_ONOFF_TO_OFF:
            cmdOnOff_off(dev_relay.unit_relay[i].ep);
            break;
        default:
            cmdOnOff_off(dev_relay.unit_relay[i].ep);
            break;
    }
}



/*
 * Short power cut detection setting. Stored in its own NV item so that the
 * relay_settings_t layout (and the settings of existing installs) is unchanged.
 */
#define NV_ITEM_APP_POWER_CUT_CFG   (NV_ITEM_APP_USER_CFG + 1)

uint8_t power_cut_detect = DEFAULT_POWER_CUT_DETECT;

nv_sts_t power_cut_detect_save() {
#if NV_ENABLE
    return nv_flashWriteNew(1, NV_MODULE_APP, NV_ITEM_APP_POWER_CUT_CFG, sizeof(power_cut_detect), &power_cut_detect);
#else
    return NV_ENABLE_PROTECT_ERROR;
#endif
}

void power_cut_detect_restore() {

    uint8_t value = DEFAULT_POWER_CUT_DETECT;

#if NV_ENABLE
    if (nv_flashReadNew(1, NV_MODULE_APP, NV_ITEM_APP_POWER_CUT_CFG, sizeof(value), &value) != NV_SUCC ||
            (value != POWER_CUT_DETECT_OFF && value != POWER_CUT_DETECT_ON)) {
        value = DEFAULT_POWER_CUT_DETECT;
    }
#endif

    power_cut_detect = value;
    g_zcl_msAttrs.power_cut_detect = value;
}

/*
 * Short mains cut handling: Power-on behavior (StartUpOnOff) is applied as soon
 * as the cut is detected, while the load is unpowered, so nothing is visible
 * when mains comes back. The new state is kept in RAM only during the cut and
 * committed to NV when mains is back: if the module reboots during the cut
 * instead, NV still holds the old state and the normal startup path applies
 * Power-on behavior exactly once.
 */
void relay_mains_cut(uint8_t i) {

    uint8_t target;

    switch(relay_settings.startUpOnOff[i]) {
        case ZCL_START_UP_ONOFF_SET_ONOFF_TO_PREVIOUS:
            return;
        case ZCL_START_UP_ONOFF_SET_ONOFF_TOGGLE:
            target = !relay_settings.status_onoff[i];
            break;
        case ZCL_START_UP_ONOFF_SET_ONOFF_TO_ON:
            target = ZCL_ONOFF_STATUS_ON;
            break;
        case ZCL_START_UP_ONOFF_SET_ONOFF_TO_OFF:
        default:
            target = ZCL_ONOFF_STATUS_OFF;
            break;
    }

    zcl_onOffAttr_t *pOnOff = zcl_onOffAttrsGet();
    pOnOff += i;
    pOnOff->onOff = relay_settings.status_onoff[i] = target;
    set_relay_status(i, target ? RELAY_ON : RELAY_OFF);
}

void relay_mains_restored(uint8_t i) {

    uint8_t mode = relay_settings.startUpOnOff[i];

    if (mode != ZCL_START_UP_ONOFF_SET_ONOFF_TO_OFF && mode != ZCL_START_UP_ONOFF_SET_ONOFF_TO_ON) {
        relay_settings_save();
    }
}

bool get_relay_status(uint8_t i) {
    return drv_gpio_read(dev_relay.unit_relay[i].rl)?true:false;
}

void set_relay_status(uint8_t i, uint8_t status) {
//    printf("set_relay_status(i = %d, status = %d). GPIO: %d\r\n", i, status, dev_relay.unit_relay[i].rl);
    if (status == RELAY_ON) {
        clear_auto_restart();
    }
    drv_gpio_write(dev_relay.unit_relay[i].rl, status);
}

#if UART_PRINTF_MODE && DEBUG_SAVE
static void print_setting_sr(nv_sts_t st, relay_settings_t *relay_settings_tmp, bool save) {


    printf("Settings %s. Return: %s\r\n", save?"saved":"restored", st==NV_SUCC?"Ok":"Error");

    printf("status_onoff1:      0x%02x\r\n", relay_settings_tmp->status_onoff[0]);
//    printf("status_onoff2:      0x%02x\r\n", relay_settings_tmp->status_onoff[1]);
    printf("startUpOnOff1:      0x%02x\r\n", relay_settings_tmp->startUpOnOff[0]);
//    printf("startUpOnOff2:      0x%02x\r\n", relay_settings_tmp->startUpOnOff[1]);
    printf("switchActions1:     0x%02x\r\n", relay_settings_tmp->switchActions[0]);
//    printf("switchActions2:     0x%02x\r\n", relay_settings_tmp->switchActions[1]);
    printf("switchType1:        0x%02x\r\n", relay_settings_tmp->switchType[0]);
//    printf("switchType2:        0x%02x\r\n", relay_settings_tmp->switchType[1]);
    printf("switch_decoupled1:  0x%02x\r\n", relay_settings_tmp->switch_decoupled[0]);
//    printf("switch_decoupled2:  0x%02x\r\n", relay_settings_tmp->switch_decoupled[1]);
    printf("current_max:        0x%04x\r\n", relay_settings_tmp->current_max);
    printf("power_max:          0x%04x\r\n", relay_settings_tmp->power_max);
    printf("voltage_min:        0x%04x\r\n", relay_settings_tmp->voltage_min);
    printf("voltage_max:        0x%04x\r\n", relay_settings_tmp->voltage_max);
    printf("time_reload:        0x%04x\r\n", relay_settings_tmp->time_reload);
    printf("protect_control:    0x%02x\r\n", relay_settings_tmp->protect_control);
    printf("auto_restart:       0x%02x\r\n", relay_settings_tmp->auto_restart);

}
#endif

nv_sts_t relay_settings_save() {
    nv_sts_t st = NV_SUCC;

#if NV_ENABLE

#if UART_PRINTF_MODE
    printf("Saved relay settings\r\n");
#endif

    relay_settings.crc = checksum((uint8_t*)&relay_settings, sizeof(relay_settings_t));
    st = nv_flashWriteNew(1, NV_MODULE_APP,  NV_ITEM_APP_USER_CFG, sizeof(relay_settings_t), (uint8_t*)&relay_settings);

#else
    st = NV_ENABLE_PROTECT_ERROR;
#endif

    return st;
}

nv_sts_t relay_settings_restore() {
    nv_sts_t st = NV_SUCC;

#if NV_ENABLE

    relay_settings_t relay_settings_tmp;

    st = nv_flashReadNew(1, NV_MODULE_APP,  NV_ITEM_APP_USER_CFG, sizeof(relay_settings_t), (uint8_t*)&relay_settings_tmp);

    if (st == NV_SUCC && relay_settings_tmp.crc == checksum((uint8_t*)&relay_settings_tmp, sizeof(relay_settings_t))) {

#if UART_PRINTF_MODE
        printf("Restored relay settings\r\n");
#if DEBUG_SAVE
        print_setting_sr(st, &relay_settings_tmp, false);
#endif
#endif

    } else {
        /* default config */
#if UART_PRINTF_MODE
        printf("Default relay settings \r\n");
#endif
        relay_settings_tmp.startUpOnOff[0] = ZCL_START_UP_ONOFF_SET_ONOFF_TO_OFF;
//        relay_settings_tmp.startUpOnOff[1] = ZCL_START_UP_ONOFF_SET_ONOFF_TO_OFF;
        relay_settings_tmp.status_onoff[0] = ZCL_ONOFF_STATUS_OFF;
//        relay_settings_tmp.status_onoff[1] = ZCL_ONOFF_STATUS_OFF;
        relay_settings_tmp.switchActions[0] = ZCL_SWITCH_ACTION_OFF_ON;
//        relay_settings_tmp.switchActions[1] = ZCL_SWITCH_ACTION_OFF_ON;
        relay_settings_tmp.switchType[0] = ZCL_SWITCH_TYPE_MOMENTARY;
//        relay_settings_tmp.switchType[1] = ZCL_SWITCH_TYPE_MOMENTARY;
        relay_settings_tmp.switch_decoupled[0] = CUSTOM_SWITCH_DECOUPLED_OFF;
//        relay_settings_tmp.switch_decoupled[1] = CUSTOM_SWITCH_DECOUPLED_OFF;
        relay_settings_tmp.current_max = DEFAULT_CURRENT_MAX;
        relay_settings_tmp.power_max = DEFAULT_POWER_MAX;
        relay_settings_tmp.voltage_min = DEFAULT_VOLTAGE_MIN;
        relay_settings_tmp.voltage_max = DEFAULT_VOLTAGE_MAX;
        relay_settings_tmp.time_reload = DEFAULT_TIME_RELOAD;
        relay_settings_tmp.protect_control = DEFAULT_PROTECT_CONTROL;
        relay_settings_tmp.auto_restart = DEFAULT_AUTORESTART;
    }

    memcpy(&relay_settings, &relay_settings_tmp, (sizeof(relay_settings_t)));
    g_zcl_onOffAttrs[0].onOff = relay_settings.status_onoff[0];
//    g_zcl_onOffAttrs[1].onOff = relay_settings.status_onoff[1];
    g_zcl_onOffAttrs[0].startUpOnOff = relay_settings.startUpOnOff[0];
//    g_zcl_onOffAttrs[1].startUpOnOff = relay_settings.startUpOnOff[1];
    g_zcl_onOffCfgAttrs[0].custom_swtichType = g_zcl_onOffCfgAttrs[0].switchType = relay_settings.switchType[0];
//    g_zcl_onOffCfgAttrs[1].custom_swtichType = g_zcl_onOffCfgAttrs[1].switchType = relay_settings.switchType[1];
    g_zcl_onOffCfgAttrs[0].switchActions = relay_settings.switchActions[0];
//    g_zcl_onOffCfgAttrs[1].switchActions = relay_settings.switchActions[1];
    g_zcl_onOffCfgAttrs[0].custom_decoupled = relay_settings.switch_decoupled[0];
//    g_zcl_onOffCfgAttrs[1].custom_decoupled = relay_settings.switch_decoupled[1];
    g_zcl_msAttrs.current_max = relay_settings.current_max;
    g_zcl_msAttrs.power_max = relay_settings.power_max;
    g_zcl_msAttrs.voltage_min = relay_settings.voltage_min;
    g_zcl_msAttrs.voltage_max = relay_settings.voltage_max;
    g_zcl_msAttrs.time_reload = relay_settings.time_reload;
    g_zcl_msAttrs.protect_control = relay_settings.protect_control;
    g_zcl_msAttrs.auto_restart = relay_settings.auto_restart;

#else
    st = NV_ENABLE_PROTECT_ERROR;
#endif

    return st;
}

void relay_settints_default() {
    relay_settings.startUpOnOff[0] = ZCL_START_UP_ONOFF_SET_ONOFF_TO_OFF;
//        relay_settings.startUpOnOff[1] = ZCL_START_UP_ONOFF_SET_ONOFF_TO_OFF;
    relay_settings.status_onoff[0] = ZCL_ONOFF_STATUS_OFF;
//        relay_settings.status_onoff[1] = ZCL_ONOFF_STATUS_OFF;
    relay_settings.switchActions[0] = ZCL_SWITCH_ACTION_OFF_ON;
//        relay_settings.switchActions[1] = ZCL_SWITCH_ACTION_OFF_ON;
    relay_settings.switchType[0] = ZCL_SWITCH_TYPE_MOMENTARY;
//        relay_settings.switchType[1] = ZCL_SWITCH_TYPE_MOMENTARY;
    relay_settings.switch_decoupled[0] = CUSTOM_SWITCH_DECOUPLED_OFF;
//        relay_settings.switch_decoupled[1] = CUSTOM_SWITCH_DECOUPLED_OFF;
    relay_settings.current_max = DEFAULT_CURRENT_MAX;
    relay_settings.power_max = DEFAULT_POWER_MAX;
    relay_settings.voltage_min = DEFAULT_VOLTAGE_MIN;
    relay_settings.voltage_max = DEFAULT_VOLTAGE_MAX;
    relay_settings.time_reload = DEFAULT_TIME_RELOAD;
    relay_settings.protect_control = DEFAULT_PROTECT_CONTROL;
    relay_settings.auto_restart = DEFAULT_AUTORESTART;

    relay_settings_save();

    power_cut_detect = DEFAULT_POWER_CUT_DETECT;
    g_zcl_msAttrs.power_cut_detect = power_cut_detect;
    power_cut_detect_save();

    g_zcl_onOffAttrs[0].onOff = relay_settings.status_onoff[0];
//    g_zcl_onOffAttrs[1].onOff = relay_settings.status_onoff[1];
    g_zcl_onOffAttrs[0].startUpOnOff = relay_settings.startUpOnOff[0];
//    g_zcl_onOffAttrs[1].startUpOnOff = relay_settings.startUpOnOff[1];
    g_zcl_onOffCfgAttrs[0].custom_swtichType = g_zcl_onOffCfgAttrs[0].switchType = relay_settings.switchType[0];
//    g_zcl_onOffCfgAttrs[1].custom_swtichType = g_zcl_onOffCfgAttrs[1].switchType = relay_settings.switchType[1];
    g_zcl_onOffCfgAttrs[0].switchActions = relay_settings.switchActions[0];
//    g_zcl_onOffCfgAttrs[1].switchActions = relay_settings.switchActions[1];
    g_zcl_onOffCfgAttrs[0].custom_decoupled = relay_settings.switch_decoupled[0];
//    g_zcl_onOffCfgAttrs[1].custom_decoupled = relay_settings.switch_decoupled[1];
    g_zcl_msAttrs.current_max = relay_settings.current_max;
    g_zcl_msAttrs.power_max = relay_settings.power_max;
    g_zcl_msAttrs.voltage_min = relay_settings.voltage_min;
    g_zcl_msAttrs.voltage_max = relay_settings.voltage_max;
    g_zcl_msAttrs.time_reload = relay_settings.time_reload;
    g_zcl_msAttrs.protect_control = relay_settings.protect_control;
    g_zcl_msAttrs.auto_restart = relay_settings.auto_restart;
}

void dev_relay_init() {
    dev_relay.amt = AMT_RELAY;
    dev_relay.unit_relay[0].ep = APP_ENDPOINT1;
    dev_relay.unit_relay[0].sw = SWITCH1_GPIO;
    dev_relay.unit_relay[0].rl = RELAY1_GPIO;

    if (relay_settings.switchType[0] == ZCL_SWITCH_TYPE_MULTIFUNCTION) {
        check_first_start(0);
    }

//    if (relay_settings.switchType[1] == ZCL_SWITCH_TYPE_MULTIFUNCTION) {
//        check_first_start(1);
//    }
}

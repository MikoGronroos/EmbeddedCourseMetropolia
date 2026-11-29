#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "pico/stdlib.h"
#include "pico/time.h"

#define I2C_PORT            i2c0
#define I2C_SDA_PIN         8
#define I2C_SCL_PIN         9
#define I2C_BAUD_RATE       400000

#define EEPROM_ADDR         0x50
#define EEPROM_TOTAL_BYTES  32768u
#define EEPROM_LED_ADDR     (EEPROM_TOTAL_BYTES - 2u)

#define LOG_START_ADDR      0x0000u
#define LOG_ENTRY_SIZE      64u
#define LOG_MAX_ENTRIES     32u
#define LOG_MAX_STR_LEN     61u

static const uint LED_PINS[3] = {20, 21, 22};
static const uint SW_PINS[3]  = {10, 11, 12};

#define DEBOUNCE_US         50000u
#define WRITE_CYCLE_MS      5u

typedef struct {
    uint8_t state;
    uint8_t not_state;
} ledstate;

static inline void set_led_state(ledstate *ls, uint8_t value) {
    ls->state = value & 0x07u;
    ls->not_state = (uint8_t)(~ls->state);
}

static inline bool led_state_is_valid(const ledstate *ls) {
    return ls->state == (uint8_t)(~ls->not_state);
}

static uint16_t crc16(const uint8_t *data_p, size_t length) {
    uint8_t x;
    uint16_t crc = 0xFFFF;
    while (length--) {
        x = (uint8_t)((crc >> 8) ^ *data_p++);
        x ^= (uint8_t)(x >> 4);
        crc = (uint16_t)((crc << 8) ^ ((uint16_t)(x << 12)) ^ ((uint16_t)(x << 5)) ^ ((uint16_t)x));
    }
    return crc;
}

static void eeprom_wait_ready(void) {
    uint8_t dummy = 0;
    absolute_time_t deadline = make_timeout_time_ms(20);
    while (!time_reached(deadline)) {
        int res = i2c_write_blocking(I2C_PORT, EEPROM_ADDR, &dummy, 0, false);
        if (res >= 0) {
            return;
        }
        sleep_us(200);
    }
    sleep_ms(WRITE_CYCLE_MS);
}

static bool eeprom_write_byte(uint16_t mem_addr, uint8_t data) {
    uint8_t buf[3] = {
        (uint8_t)(mem_addr >> 8),
        (uint8_t)(mem_addr & 0xFFu),
        data
    };
    int ret = i2c_write_blocking(I2C_PORT, EEPROM_ADDR, buf, sizeof(buf), false);
    if (ret < 0) {
        return false;
    }
    eeprom_wait_ready();
    return true;
}

static bool eeprom_read_byte(uint16_t mem_addr, uint8_t *out) {
    uint8_t addr_buf[2] = {
        (uint8_t)(mem_addr >> 8),
        (uint8_t)(mem_addr & 0xFFu)
    };
    int ret = i2c_write_blocking(I2C_PORT, EEPROM_ADDR, addr_buf, sizeof(addr_buf), true);
    if (ret < 0) {
        return false;
    }
    ret = i2c_read_blocking(I2C_PORT, EEPROM_ADDR, out, 1, false);
    return ret == 1;
}

static bool eeprom_write_page(uint16_t mem_addr, const uint8_t *data, size_t len) {
    if (len == 0 || len > LOG_ENTRY_SIZE) {
        return false;
    }
    uint8_t buf[2 + LOG_ENTRY_SIZE];
    buf[0] = (uint8_t)(mem_addr >> 8);
    buf[1] = (uint8_t)(mem_addr & 0xFFu);
    memcpy(&buf[2], data, len);

    int ret = i2c_write_blocking(I2C_PORT, EEPROM_ADDR, buf, 2 + len, false);
    if (ret < 0) {
        return false;
    }
    eeprom_wait_ready();
    return true;
}

static bool eeprom_read_bytes(uint16_t mem_addr, uint8_t *dst, size_t len) {
    uint8_t addr_buf[2] = {
        (uint8_t)(mem_addr >> 8),
        (uint8_t)(mem_addr & 0xFFu)
    };
    int ret = i2c_write_blocking(I2C_PORT, EEPROM_ADDR, addr_buf, sizeof(addr_buf), true);
    if (ret < 0) {
        return false;
    }
    ret = i2c_read_blocking(I2C_PORT, EEPROM_ADDR, dst, len, false);
    return ret == (int)len;
}

static double seconds_since_boot(void) {
    return (double)time_us_64() / 1000000.0;
}

static void apply_leds_hardware(uint8_t state_mask) {
    for (int i = 0; i < 3; i++) {
        gpio_put(LED_PINS[i], (state_mask & (1u << i)) != 0);
    }
}

static void format_led_message(char *dst, size_t dst_size, uint8_t state_mask) {
    double sec = seconds_since_boot();
    snprintf(dst, dst_size, "[%.2f s] LEDs -> LED0:%d LED1:%d LED2:%d (0x%02X)",
             sec,
             (state_mask & (1u << 0)) ? 1 : 0,
             (state_mask & (1u << 1)) ? 1 : 0,
             (state_mask & (1u << 2)) ? 1 : 0,
             state_mask);
}

static bool save_led_state_eeprom(uint8_t state_mask) {
    ledstate ls;
    set_led_state(&ls, state_mask);
    uint8_t raw[2] = {ls.state, ls.not_state};
    return eeprom_write_page(EEPROM_LED_ADDR, raw, sizeof(raw));
}

static uint8_t load_led_state_eeprom(void) {
    uint8_t raw[2] = {0};
    ledstate ls = {0};
    if (eeprom_read_bytes(EEPROM_LED_ADDR, raw, sizeof(raw))) {
        ls.state = raw[0];
        ls.not_state = raw[1];
        if (led_state_is_valid(&ls)) {
            return ls.state & 0x07u;
        }
    }
    return (1u << 1);
}

static bool log_entry_is_valid(const uint8_t entry[LOG_ENTRY_SIZE], size_t *out_str_len) {
    if (entry[0] == 0x00u) {
        return false;
    }

    int null_idx = -1;
    for (int i = 0; i < 62; i++) {
        if (entry[i] == 0x00u) {
            null_idx = i;
            break;
        }
    }
    if (null_idx <= 0) {
        return false;
    }

    size_t total_len = (size_t)null_idx + 3u;
    if (total_len > LOG_ENTRY_SIZE) {
        return false;
    }

    if (crc16(entry, total_len) != 0) {
        return false;
    }

    if (out_str_len) {
        *out_str_len = (size_t)null_idx;
    }
    return true;
}

static bool log_erase(void) {
    for (uint32_t i = 0; i < LOG_MAX_ENTRIES; i++) {
        uint16_t addr = (uint16_t)(LOG_START_ADDR + i * LOG_ENTRY_SIZE);
        if (!eeprom_write_byte(addr, 0x00u)) {
            return false;
        }
    }
    return true;
}

static void log_read_all(void) {
    uint8_t entry[LOG_ENTRY_SIZE];
    printf("--- EEPROM Log Start ---\n");
    for (uint32_t i = 0; i < LOG_MAX_ENTRIES; i++) {
        uint16_t addr = (uint16_t)(LOG_START_ADDR + i * LOG_ENTRY_SIZE);
        size_t str_len = 0;
        if (!eeprom_read_bytes(addr, entry, LOG_ENTRY_SIZE) || !log_entry_is_valid(entry, &str_len)) {
            break;
        }
        entry[str_len] = '\0';
        printf("[%lu] %s\n", (unsigned long)i, (const char *)entry);
    }
    printf("--- EEPROM Log End ---\n");
}

static bool log_append(const char *msg) {
    if (!msg || msg[0] == '\0') {
        return false;
    }

    uint8_t entry[LOG_ENTRY_SIZE];
    int slot = -1;

    for (uint32_t i = 0; i < LOG_MAX_ENTRIES; i++) {
        uint16_t addr = (uint16_t)(LOG_START_ADDR + i * LOG_ENTRY_SIZE);
        if (!eeprom_read_bytes(addr, entry, LOG_ENTRY_SIZE) || !log_entry_is_valid(entry, NULL)) {
            slot = (int)i;
            break;
        }
    }

    if (slot < 0) {
        if (!log_erase()) {
            return false;
        }
        slot = 0;
    }

    size_t len = strlen(msg);
    if (len > LOG_MAX_STR_LEN) {
        len = LOG_MAX_STR_LEN;
    }

    uint8_t buf[LOG_ENTRY_SIZE] = {0};
    memcpy(buf, msg, len);
    buf[len] = '\0';

    size_t crc_input_len = len + 1u;
    uint16_t crc = crc16(buf, crc_input_len);
    buf[crc_input_len]     = (uint8_t)(crc >> 8);
    buf[crc_input_len + 1] = (uint8_t)(crc & 0xFFu);

    uint16_t target_addr = (uint16_t)(LOG_START_ADDR + (uint32_t)slot * LOG_ENTRY_SIZE);
    return eeprom_write_page(target_addr, buf, crc_input_len + 2u);
}

static void poll_serial_commands(void) {
    static char cmd_buf[32];
    static size_t cmd_len = 0;

    int ch = getchar_timeout_us(0);
    while (ch != PICO_ERROR_TIMEOUT) {
        if (ch == '\r' || ch == '\n') {
            if (cmd_len > 0) {
                cmd_buf[cmd_len] = '\0';
                for (size_t i = 0; i < cmd_len; i++) {
                    cmd_buf[i] = (char)tolower((unsigned char)cmd_buf[i]);
                }
                if (strcmp(cmd_buf, "read") == 0) {
                    log_read_all();
                } else if (strcmp(cmd_buf, "erase") == 0) {
                    if (log_erase()) {
                        printf("Log erased.\n");
                    } else {
                        printf("Failed to erase log.\n");
                    }
                }
                cmd_len = 0;
            }
        } else if (cmd_len < sizeof(cmd_buf) - 1u) {
            cmd_buf[cmd_len++] = (char)ch;
        }
        ch = getchar_timeout_us(0);
    }
}

int main(void) {
    stdio_init_all();
    sleep_ms(1500);

    i2c_init(I2C_PORT, I2C_BAUD_RATE);
    gpio_set_function(I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(I2C_SDA_PIN);
    gpio_pull_up(I2C_SCL_PIN);

    for (int i = 0; i < 3; i++) {
        gpio_init(LED_PINS[i]);
        gpio_set_dir(LED_PINS[i], GPIO_OUT);

        gpio_init(SW_PINS[i]);
        gpio_set_dir(SW_PINS[i], GPIO_IN);
        gpio_pull_up(SW_PINS[i]);
    }

    uint8_t current_leds = load_led_state_eeprom();
    apply_leds_hardware(current_leds);
    save_led_state_eeprom(current_leds);

    char msg[128];
    format_led_message(msg, sizeof(msg), current_leds);
    printf("%s\n", msg);

    log_append("Boot");
    log_append(msg);

    bool prev_pressed[3] = {false, false, false};
    absolute_time_t last_change[3] = {nil_time, nil_time, nil_time};

    while (true) {
        poll_serial_commands();

        for (int i = 0; i < 3; i++) {
            bool raw_pressed = (gpio_get(SW_PINS[i]) == 0);
            if (raw_pressed && !prev_pressed[i]) {
                if (is_nil_time(last_change[i]) ||
                    absolute_time_diff_us(last_change[i], get_absolute_time()) > DEBOUNCE_US) {
                    current_leds ^= (1u << i);
                    apply_leds_hardware(current_leds);
                    save_led_state_eeprom(current_leds);

                    format_led_message(msg, sizeof(msg), current_leds);
                    printf("%s\n", msg);
                    log_append(msg);

                    last_change[i] = get_absolute_time();
                }
            }
            prev_pressed[i] = raw_pressed;
        }

        sleep_ms(10);
    }
}

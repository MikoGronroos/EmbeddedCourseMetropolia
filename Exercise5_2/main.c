#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"

#define I2C_PORT i2c0
#define I2C_SDA_PIN 16
#define I2C_SCL_PIN 17
#define I2C_BAUDRATE 100000
#define I2C_TIMEOUT_US 20000

#define EEPROM_ADDR 0x50
#define EEPROM_SIZE 32768
#define EEPROM_WRITE_TIMEOUT_MS 50
#define EEPROM_PAGE_SIZE 64

#define LOG_ADDRESS 0
#define LOG_SIZE 2048
#define LOG_ENTRY_SIZE 64
#define LOG_ENTRY_COUNT (LOG_SIZE / LOG_ENTRY_SIZE)
#define LOG_MAX_STRING 61

#define COMMAND_SIZE 16

#define LED_COUNT 3
#define DEFAULT_STATE 0x02
#define STATE_MASK 0x07

#define DEBOUNCE_SAMPLES 20
#define SAMPLE_PERIOD_MS 1

typedef struct ledstate {
    uint8_t state;
    uint8_t not_state;
} ledstate;

typedef struct button {
    uint pin;
    bool stable_level;
    uint count;
} button;

typedef struct command_line {
    char text[COMMAND_SIZE];
    size_t length;
    bool overflow;
} command_line;

#define STATE_ADDRESS ((uint16_t) (EEPROM_SIZE - sizeof(ledstate)))

static const uint led_pins[LED_COUNT] = {22, 21, 20};
static const uint button_pins[LED_COUNT] = {7, 8, 9};
static uint32_t log_used;

static void set_led_state(ledstate *ls, uint8_t value) {
    ls->state = value;
    ls->not_state = (uint8_t) ~value;
}

static bool led_state_is_valid(const ledstate *ls) {
    return ls->state == (uint8_t) ~ls->not_state && (ls->state & ~STATE_MASK) == 0;
}

static bool eeprom_wait_ready(uint16_t address) {
    uint8_t buf[2] = {(uint8_t) (address >> 8), (uint8_t) address};
    absolute_time_t deadline = make_timeout_time_ms(EEPROM_WRITE_TIMEOUT_MS);

    do {
        if (i2c_write_timeout_us(I2C_PORT, EEPROM_ADDR, buf, sizeof(buf), false, I2C_TIMEOUT_US) == (int) sizeof(buf)) {
            return true;
        }
    } while (!time_reached(deadline));

    return false;
}

static bool eeprom_write(uint16_t address, const uint8_t *data, size_t length) {
    uint8_t buf[2 + EEPROM_PAGE_SIZE];

    if (length > (size_t) (EEPROM_PAGE_SIZE - (address % EEPROM_PAGE_SIZE))) {
        return false;
    }

    buf[0] = (uint8_t) (address >> 8);
    buf[1] = (uint8_t) address;
    memcpy(&buf[2], data, length);

    if (!eeprom_wait_ready(address)) {
        return false;
    }

    if (i2c_write_timeout_us(I2C_PORT, EEPROM_ADDR, buf, length + 2, false, I2C_TIMEOUT_US) != (int) (length + 2)) {
        return false;
    }

    return eeprom_wait_ready(address);
}

static bool eeprom_read(uint16_t address, uint8_t *data, size_t length) {
    uint8_t buf[2] = {(uint8_t) (address >> 8), (uint8_t) address};

    if (!eeprom_wait_ready(address)) {
        return false;
    }

    if (i2c_write_timeout_us(I2C_PORT, EEPROM_ADDR, buf, sizeof(buf), true, I2C_TIMEOUT_US) != (int) sizeof(buf)) {
        return false;
    }

    return i2c_read_timeout_us(I2C_PORT, EEPROM_ADDR, data, length, false, I2C_TIMEOUT_US) == (int) length;
}

static bool eeprom_save_state(const ledstate *ls) {
    uint8_t data[2] = {ls->state, ls->not_state};

    return eeprom_write(STATE_ADDRESS, data, sizeof(data));
}

static bool eeprom_load_state(ledstate *ls) {
    uint8_t data[2];

    if (!eeprom_read(STATE_ADDRESS, data, sizeof(data))) {
        return false;
    }

    ls->state = data[0];
    ls->not_state = data[1];
    return true;
}

static uint16_t crc16(const uint8_t *data_p, size_t length) {
    uint8_t x;
    uint16_t crc = 0xFFFF;

    while (length--) {
        x = crc >> 8 ^ *data_p++;
        x ^= x >> 4;
        crc = (crc << 8) ^ ((uint16_t) (x << 12)) ^ ((uint16_t) (x << 5)) ^ ((uint16_t) x);
    }
    return crc;
}

static uint16_t log_entry_address(uint index) {
    return (uint16_t) (LOG_ADDRESS + index * LOG_ENTRY_SIZE);
}

static bool log_entry_is_valid(const uint8_t *entry) {
    if (entry[0] == '\0') {
        return false;
    }

    const uint8_t *end = memchr(entry, '\0', LOG_MAX_STRING + 1);

    if (end == NULL) {
        return false;
    }

    size_t length = (size_t) (end - entry);

    return crc16(entry, length + 3) == 0;
}

static bool log_read_entry(uint index, uint8_t *entry) {
    return eeprom_read(log_entry_address(index), entry, LOG_ENTRY_SIZE) && log_entry_is_valid(entry);
}

static void log_scan(void) {
    uint8_t entry[LOG_ENTRY_SIZE];

    log_used = 0;

    for (uint i = 0; i < LOG_ENTRY_COUNT; i++) {
        if (log_read_entry(i, entry)) {
            log_used |= 1u << i;
        }
    }
}

static bool log_erase(void) {
    const uint8_t zero = 0;
    bool ok = true;

    for (uint i = 0; i < LOG_ENTRY_COUNT; i++) {
        if (eeprom_write(log_entry_address(i), &zero, 1)) {
            log_used &= ~(1u << i);
        } else {
            ok = false;
        }
    }

    return ok;
}

static bool log_write(const char *message) {
    uint8_t entry[LOG_ENTRY_SIZE];
    size_t length = strlen(message);
    uint index = 0;

    if (length == 0) {
        return false;
    }

    if (length > LOG_MAX_STRING) {
        length = LOG_MAX_STRING;
    }

    memcpy(entry, message, length);
    entry[length] = '\0';

    uint16_t crc = crc16(entry, length + 1);
    entry[length + 1] = (uint8_t) (crc >> 8);
    entry[length + 2] = (uint8_t) crc;

    while (index < LOG_ENTRY_COUNT && (log_used & (1u << index))) {
        index++;
    }

    if (index == LOG_ENTRY_COUNT) {
        if (!log_erase()) {
            return false;
        }
        index = 0;
    }

    if (!eeprom_write(log_entry_address(index), entry, length + 3)) {
        return false;
    }

    log_used |= 1u << index;
    return true;
}

static void log_print(void) {
    uint8_t entry[LOG_ENTRY_SIZE];
    uint i = 0;

    while (i < LOG_ENTRY_COUNT && log_read_entry(i, entry)) {
        printf("%s\n", (const char *) entry);
        i++;
    }

    if (i == 0) {
        printf("Log is empty\n");
    }
}

static void run_command(const char *command) {
    if (strcmp(command, "read") == 0) {
        log_print();
    } else if (strcmp(command, "erase") == 0) {
        printf(log_erase() ? "Log erased\n" : "Log erase failed\n");
    } else {
        printf("Unknown command\n");
    }
}

static void poll_commands(command_line *line) {
    int c;

    while ((c = getchar_timeout_us(0)) >= 0) {
        if (c == '\r' || c == '\n') {
            line->text[line->length] = '\0';

            if (line->overflow) {
                printf("Unknown command\n");
            } else if (line->length > 0) {
                run_command(line->text);
            }

            line->length = 0;
            line->overflow = false;
        } else if (c == '\b' || c == 127) {
            if (line->length > 0) {
                line->length--;
            }
        } else if (line->length < COMMAND_SIZE - 1) {
            line->text[line->length++] = (char) c;
        } else {
            line->overflow = true;
        }
    }
}

static void apply_leds(const ledstate *ls) {
    for (int i = 0; i < LED_COUNT; i++) {
        gpio_put(led_pins[i], (ls->state >> i) & 1u);
    }
}

static void format_state(const ledstate *ls, char *message, size_t size) {
    unsigned long long seconds = time_us_64() / 1000000u;

    snprintf(message, size, "Time: %llu s, LED0: %s, LED1: %s, LED2: %s",
             seconds,
             (ls->state & 0x01) ? "ON" : "OFF",
             (ls->state & 0x02) ? "ON" : "OFF",
             (ls->state & 0x04) ? "ON" : "OFF");
}

static void init_leds(void) {
    for (int i = 0; i < LED_COUNT; i++) {
        gpio_init(led_pins[i]);
        gpio_set_dir(led_pins[i], GPIO_OUT);
    }
}

static void init_buttons(button *buttons) {
    for (int i = 0; i < LED_COUNT; i++) {
        gpio_init(button_pins[i]);
        gpio_set_dir(button_pins[i], GPIO_IN);
        gpio_pull_up(button_pins[i]);
    }

    sleep_ms(10);

    for (int i = 0; i < LED_COUNT; i++) {
        buttons[i].pin = button_pins[i];
        buttons[i].stable_level = gpio_get(button_pins[i]);
        buttons[i].count = 0;
    }
}

static bool button_pressed(button *b) {
    bool level = gpio_get(b->pin);

    if (level == b->stable_level) {
        b->count = 0;
        return false;
    }

    if (++b->count < DEBOUNCE_SAMPLES) {
        return false;
    }

    b->stable_level = level;
    b->count = 0;
    return !level;
}

static void init_i2c(void) {
    i2c_init(I2C_PORT, I2C_BAUDRATE);
    gpio_set_function(I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(I2C_SDA_PIN);
    gpio_pull_up(I2C_SCL_PIN);
}

int main(void) {
    button buttons[LED_COUNT];
    ledstate leds;
    command_line line = {0};
    char message[LOG_MAX_STRING + 1];

    stdio_init_all();
    init_leds();
    init_buttons(buttons);
    init_i2c();

    if (!eeprom_load_state(&leds)) {
        printf("EEPROM read failed, using default state\n");
        set_led_state(&leds, DEFAULT_STATE);
    } else if (!led_state_is_valid(&leds)) {
        printf("No valid state in EEPROM, using default state\n");
        set_led_state(&leds, DEFAULT_STATE);
    }

    apply_leds(&leds);
    format_state(&leds, message, sizeof(message));
    printf("%s\n", message);

    log_scan();

    if (!log_write("Boot")) {
        printf("Log write failed\n");
    }

    while (true) {
        uint8_t toggle = 0;

        for (int i = 0; i < LED_COUNT; i++) {
            if (button_pressed(&buttons[i])) {
                toggle |= (uint8_t) (1u << i);
            }
        }

        if (toggle) {
            set_led_state(&leds, leds.state ^ toggle);
            apply_leds(&leds);
            format_state(&leds, message, sizeof(message));
            printf("%s\n", message);

            if (!eeprom_save_state(&leds)) {
                printf("EEPROM write failed\n");
            }

            if (!log_write(message)) {
                printf("Log write failed\n");
            }
        }

        poll_commands(&line);

        sleep_ms(SAMPLE_PERIOD_MS);
    }
}

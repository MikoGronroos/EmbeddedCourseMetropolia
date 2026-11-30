#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include "pico/stdlib.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"

#define I2C_PORT i2c0
#define I2C_SDA_PIN 16
#define I2C_SCL_PIN 17
#define I2C_BAUDRATE 100000
#define I2C_TIMEOUT_US 5000

#define EEPROM_ADDR 0x50
#define EEPROM_SIZE 32768
#define EEPROM_WRITE_TIMEOUT_MS 50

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

#define STATE_ADDRESS ((uint16_t) (EEPROM_SIZE - sizeof(ledstate)))

static const uint led_pins[LED_COUNT] = {22, 21, 20};
static const uint button_pins[LED_COUNT] = {7, 8, 9};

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

static bool eeprom_save_state(const ledstate *ls) {
    uint8_t buf[4] = {
        (uint8_t) (STATE_ADDRESS >> 8),
        (uint8_t) STATE_ADDRESS,
        ls->state,
        ls->not_state
    };

    if (!eeprom_wait_ready(STATE_ADDRESS)) {
        return false;
    }

    if (i2c_write_timeout_us(I2C_PORT, EEPROM_ADDR, buf, sizeof(buf), false, I2C_TIMEOUT_US) != (int) sizeof(buf)) {
        return false;
    }

    return eeprom_wait_ready(STATE_ADDRESS);
}

static bool eeprom_load_state(ledstate *ls) {
    uint8_t address[2] = {(uint8_t) (STATE_ADDRESS >> 8), (uint8_t) STATE_ADDRESS};
    uint8_t data[2];

    if (!eeprom_wait_ready(STATE_ADDRESS)) {
        return false;
    }

    if (i2c_write_timeout_us(I2C_PORT, EEPROM_ADDR, address, sizeof(address), true, I2C_TIMEOUT_US) != (int) sizeof(address)) {
        return false;
    }

    if (i2c_read_timeout_us(I2C_PORT, EEPROM_ADDR, data, sizeof(data), false, I2C_TIMEOUT_US) != (int) sizeof(data)) {
        return false;
    }

    ls->state = data[0];
    ls->not_state = data[1];
    return true;
}

static void apply_leds(const ledstate *ls) {
    for (int i = 0; i < LED_COUNT; i++) {
        gpio_put(led_pins[i], (ls->state >> i) & 1u);
    }
}

static void print_state(const ledstate *ls) {
    unsigned long long seconds = time_us_64() / 1000000u;

    printf("Time: %llu s, LED0: %s, LED1: %s, LED2: %s\n",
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
    print_state(&leds);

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
            print_state(&leds);

            if (!eeprom_save_state(&leds)) {
                printf("EEPROM write failed\n");
            }
        }

        sleep_ms(SAMPLE_PERIOD_MS);
    }
}

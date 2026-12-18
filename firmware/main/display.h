#pragma once
#include <stdbool.h>
#include <stdint.h>

#if STICK_LAN_MOTION
// Network byte order, zero while offline. Labels are static, up to 10 glyphs.
// Only the low-priority display task calls this nonblocking producer.
typedef struct {
    uint32_t ip;
    const char *state;
    const char *failure;
    unsigned motor;
} lcd_relay_t;
bool display_snapshot(lcd_relay_t *out);
typedef struct { unsigned centivolts; bool charging; } lcd_power_t;
lcd_power_t display_power(void);
#endif

typedef enum { LCD_IDLE, LCD_READING, LCD_OK, LCD_ERROR } lcd_read_t;

void display_start(void *pmic);
void display_usb(bool ready);
void display_read(lcd_read_t result);
const char *display_status(void);

#pragma once
#include <stdint.h>
#include <string.h>
#include "display.h"

enum { LCD_WIDTH = 135, LCD_HEIGHT = 240, LCD_TOP = 90, LCD_CARD = 50 };
enum { NAVY = 0x0864, PANEL = 0x10e6, WHITE = 0xffff, PALE = 0xadbc,
       MINT = 0x4fd7, GOLD = 0xfe0a, RED = 0xfaaa, BLUE = 0x65ff };

typedef struct {
    const char *label, *value;
    uint16_t color;
} lcd_card_t;

#if STICK_LAN_MOTION
#include <stdio.h>

static unsigned relay_changes(const lcd_relay_t *old, const lcd_relay_t *next,
                              bool old_usb, bool usb)
{
    if (!old->state) return 7;
    bool changed = old->failure && next->failure ?
                   old->motor != next->motor || strcmp(old->failure, next->failure) :
                   old->failure || next->failure || strcmp(old->state, next->state);
    return (old->ip != next->ip) | ((old_usb != usb) << 1) | (changed << 2);
}

// Only the card being sent to SPI needs a scratch string.
static lcd_card_t relay_card(unsigned i, const lcd_relay_t *s, bool usb, char text[16])
{
    if (i == 0) {
        if (!s->ip) return (lcd_card_t){"WI-FI", "WAITING", GOLD};
        const unsigned char *ip = (const unsigned char *)&s->ip;
        snprintf(text, 16, "%u.%u.%u.%u", (unsigned)ip[0], (unsigned)ip[1],
                 (unsigned)ip[2], (unsigned)ip[3]);
        return (lcd_card_t){"WIFI READY", text, MINT};
    }
    if (i == 1) return (lcd_card_t){"REACHY USB", usb ? "READY" : "WAITING", usb ? MINT : GOLD};
    if (s->failure) {
        if (s->motor < 10 || s->motor > 18) return (lcd_card_t){"ERROR", s->failure, RED};
        memcpy(text, "ERROR ID10", 11);
        text[9] = '0' + s->motor - 10;
        return (lcd_card_t){text, s->failure, RED};
    }
    uint16_t color = !strcmp(s->state, "TORQUE ON") ? MINT :
                     !strcmp(s->state, "ARMED") || !strcmp(s->state, "STOPPING") ? GOLD : BLUE;
    return (lcd_card_t){"MOTION", s->state, color};
}
#else
static lcd_card_t card_for(unsigned i, bool wifi, bool usb, lcd_read_t last)
{
    if (i == 0) return (lcd_card_t){"WI-FI", wifi ? "JOINED" : "WAITING", wifi ? MINT : GOLD};
    if (i == 1) return (lcd_card_t){"USB LINK", usb ? "READY" : "WAITING", usb ? MINT : GOLD};
    if (last == LCD_READING) return (lcd_card_t){"ID17 READ", "READING", BLUE};
    if (last == LCD_OK) return (lcd_card_t){"ID17 READ", "LAST OK", MINT};
    if (last == LCD_ERROR) return (lcd_card_t){"ID17 READ", "LAST ERR", RED};
    return (lcd_card_t){"ID17 READ", "IDLE", PALE};
}

#endif

#include "display_face.h"

// Five columns per glyph, bit 0 at the top. Only the dashboard alphabet.
static const uint8_t font[][5] = {
    [' ' - ' '] = {0},
    ['-' - ' '] = {8,8,8,8,8},
    ['.' - ' '] = {0,96,96,0,0},
    ['0' - ' '] = {62,81,73,69,62},
    ['2' - ' '] = {66,97,81,73,70},
    ['3' - ' '] = {33,65,69,75,49},
    ['4' - ' '] = {24,20,18,127,16},
    ['5' - ' '] = {39,69,69,69,57},
    ['6' - ' '] = {60,74,73,73,48},
    ['8' - ' '] = {54,73,73,73,54},
    ['9' - ' '] = {6,73,73,41,30},
    ['1' - ' '] = {0,66,127,64,0},
    ['7' - ' '] = {1,97,17,9,7},
    ['A' - ' '] = {126,9,9,9,126},
    ['B' - ' '] = {127,73,73,73,54},
    ['C' - ' '] = {62,65,65,65,34},
    ['D' - ' '] = {127,65,65,34,28},
    ['E' - ' '] = {127,73,73,73,65},
    ['F' - ' '] = {127,9,9,9,1},
    ['G' - ' '] = {62,65,73,73,58},
    ['H' - ' '] = {127,8,8,8,127},
    ['I' - ' '] = {65,65,127,65,65},
    ['J' - ' '] = {32,64,65,63,1},
    ['K' - ' '] = {127,8,20,34,65},
    ['L' - ' '] = {127,64,64,64,64},
    ['N' - ' '] = {127,2,12,16,127},
    ['O' - ' '] = {62,65,65,65,62},
    ['R' - ' '] = {127,9,25,41,70},
    ['S' - ' '] = {38,73,73,73,50},
    ['T' - ' '] = {1,1,127,1,1},
    ['U' - ' '] = {63,64,64,64,63},
    ['W' - ' '] = {63,64,56,64,63},
    ['M' - ' '] = {127,2,12,2,127},
    ['P' - ' '] = {127,9,9,9,6},
    ['Q' - ' '] = {62,65,81,33,94},
    ['V' - ' '] = {31,32,64,32,31},
    ['X' - ' '] = {99,20,8,20,99},
    ['Z' - ' '] = {97,81,73,69,67},
    ['Y' - ' '] = {3,4,120,4,3},
};

static void draw_text_row(uint16_t *line, int y, const char *s, int scale, uint16_t color)
{
    if (y < 0 || y >= 7 * scale) return;
    int x = (LCD_WIDTH - ((int)strlen(s) * 6 - 1) * scale) / 2;
    for (; *s; ++s, x += 6 * scale) {
        const unsigned glyph = (unsigned)*s - ' ';
        if (glyph >= sizeof(font) / sizeof(font[0]) || x < 0 || x + 5 * scale > LCD_WIDTH) return;
        for (int i = 0; i < 5 * scale; ++i)
            if (font[glyph][i / scale] & (1U << (y / scale))) line[x + i] = color;
    }
}

// Draw a single physical scanline at a time. No framebuffer or heap.
static void draw_row(uint16_t *line, int y, const lcd_card_t *card, face_frame_t frame)
{
    for (int x = 0; x < LCD_WIDTH; ++x) line[x] = NAVY;
    if (!card) {
        face_row(line, y, frame);
        if (frame.centivolts && y >= 11 && y < 18) {
            unsigned v = frame.centivolts;
            char label[] = {'0'+v/100, '.', '0'+v/10%10, '0'+v%10, 'V', 0};
            draw_text_row(line, y-11, label, 1, PALE);
            if (frame.charging) {
                static const uint8_t bolt[] = {6,6,3,15,12,6,2};
                for (int i=0; i<4; ++i)
                    if (bolt[y-11] & (1u << i)) line[45+i] = GOLD;
            }
        }
    } else {
        if (y < LCD_CARD - 6) {
            int inset = (y < 3 || y >= LCD_CARD - 9) ? 9 : 6;
            for (int x = inset; x < LCD_WIDTH - inset; ++x)
                line[x] = y >= LCD_CARD - 9 ? card->color : PANEL;
        }
        draw_text_row(line, y - 5, card->label, 2, PALE);
        // Keep the common short IPv4 address large. Even a 15-character
        // address fits at single width with the same 14-pixel height.
        if (y >= 23 && y < 37) {
            bool narrow = strlen(card->value) > 10;
            draw_text_row(line, narrow ? (y-23)/2 : y-23, card->value, narrow ? 1 : 2, card->color);
        }
    }
    for (int x = 0; x < LCD_WIDTH; ++x) line[x] = (line[x] << 8) | (line[x] >> 8);
}

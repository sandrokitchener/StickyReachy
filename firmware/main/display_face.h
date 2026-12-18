#pragma once
// Draw directly into the current RGB565 scanline. Coordinates use the
// 135 x 90 header, with the two halves mirrored around x = 67.
typedef enum {
    FACE_WAIT, FACE_LOOK, FACE_READY, FACE_ARMED, FACE_ACTIVE, FACE_STOP, FACE_FAULT
} face_t;

#if STICK_LAN_MOTION
static face_t relay_face(const lcd_relay_t *s, bool usb)
{
    if (s->failure) return FACE_FAULT;
    if (!strcmp(s->state, "STOPPING")) return FACE_STOP;
    if (!strcmp(s->state, "TORQUE ON")) return FACE_ACTIVE;
    if (!strcmp(s->state, "ARMED") || !strcmp(s->state, "A HELD") ||
        !strcmp(s->state, "PRELOAD") || !strcmp(s->state, "ENABLING")) return FACE_ARMED;
    if (!s->ip || !usb) return FACE_WAIT;
    return !strcmp(s->state, "NO SESSION") ? FACE_LOOK : FACE_READY;
}
#endif

// One step per existing 100 ms dashboard tick. Holds cost no SPI traffic.
enum { IDLE_PERIOD = 80 };
typedef struct {
    face_t face;
    int8_t gaze, left, right;
    uint8_t blink;
    unsigned centivolts;
    bool charging;
} face_frame_t;

static face_frame_t idle_frame(face_t face, unsigned tick)
{
    face_frame_t f = {.face = face};
    if (face != FACE_LOOK && face != FACE_READY && face != FACE_WAIT) return f;
    unsigned t = tick % IDLE_PERIOD;
    // The nearer antenna leads the glance. The other follows a beat later.
    static const int8_t flick[] = {-4,-9,-8,-4,1,2,0};
    if (t >= 13 && t < 20) f.left = flick[t-13];
    if (t >= 15 && t < 22) f.right = flick[t-15] / 2;
    if (t >= 50 && t < 57) f.right = flick[t-50];
    if (face == FACE_WAIT) return f;
    int rest = face == FACE_LOOK ? 4 : 0;
    f.gaze = rest;
    if (t == 13 || t == 25) f.gaze = (rest-5)/2;
    if (t >= 14 && t < 25) f.gaze = -5;
    if (t == 50 || t == 60) f.gaze = (rest+5)/2;
    if (t >= 51 && t < 60) f.gaze = 5;
    if (t == 28 || t == 30 || t == 68 || t == 70) f.blink = 1;
    if (t == 29 || t == 69) f.blink = 2;
    return f;
}

static void face_span(uint16_t *line, int center, int radius, uint16_t color)
{
    for (int x = center - radius; x <= center + radius; ++x) line[x] = color;
}

static void face_disc(uint16_t *line, int x, int dy, int r, uint16_t color)
{
    int room = r*r - dy*dy;
    if (room < 0) return;
    while (r*r > room) --r;
    face_span(line, x, r, color);
}

static void face_row(uint16_t *line, int y, face_frame_t f)
{
    face_t face = f.face;
    static const uint16_t accent[] = {GOLD, BLUE, MINT, GOLD, MINT, GOLD, RED};
    uint16_t tint = accent[face];
    int dy = y - 54;
    int distance = dy < 0 ? -dy : dy;
    // Warm white shell with a shaded lower rim and a black lens bridge.
    if (distance <= 26) {
        int corner = distance > 6 ? distance - 6 : 0;
        int radius = 20;
        while (radius*radius + corner*corner > 400) --radius;
        face_span(line, 67, 31 + radius, dy > 21 ? PALE : 0xffbd);
        if (distance <= 2) face_span(line, 67, 12, NAVY);
    }
    for (int side = -1; side <= 1; side += 2) {
        int tilt = face == FACE_WAIT || face == FACE_FAULT ? 20 :
                   face == FACE_ARMED ? 0 : face == FACE_LOOK && side < 0 ? 15 : 6;
        tilt += side < 0 ? f.left : f.right;
        int tip = 67 + side * (32 + tilt);
        int top = 6 + tilt*tilt/44;
        if (y >= top && y <= 30) {
            int stem = tip - side * tilt * (y - top) / (30 - top);
            face_span(line, stem, 2, WHITE);
            if (y >= 22 && y <= 26) face_span(line, stem, 4, PALE);
        }
        face_disc(line, tip, y - top, 4, tint);
        int x = 67 + side * 23;
        face_disc(line, x, dy, 18, NAVY);
        face_disc(line, x, dy, 15, face == FACE_ARMED ? GOLD : PANEL);
        face_disc(line, x, dy, 13, 0x0001);
        switch (face) {
        case FACE_WAIT:
            if (dy >= 2 && dy <= 4) face_span(line, x, 8, tint);
            break;
        case FACE_FAULT:
            if (distance <= 7) {
                face_span(line, x + dy, 2, RED);
                face_span(line, x - dy, 2, RED);
            }
            break;
        case FACE_STOP:
            if (distance <= 7) {
                face_span(line, x - 4, 2, GOLD);
                face_span(line, x + 4, 2, GOLD);
            }
            break;
        case FACE_ACTIVE:
            for (int i = -9; i <= 9; ++i) {
                int arc = dy + 5 - i*i/10;
                if (arc >= 0 && arc <= 4) line[x+i] = MINT;
            }
            break;
        default:
            if (f.blink == 2) {
                if (distance <= 1) face_span(line, x, 8, tint);
                break;
            }
            if (f.blink && distance > 3) break;
            x += f.gaze;
            face_disc(line, x, dy, face == FACE_ARMED ? 10 : 7, tint);
            face_disc(line, x, dy, face == FACE_ARMED ? 7 : 4, NAVY);
            face_disc(line, x-3, dy+4, 3, WHITE);
            face_disc(line, x+3, dy-3, 1, WHITE);
            break;
        }
    }
}

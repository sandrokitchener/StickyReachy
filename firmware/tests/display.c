#include <assert.h>
#include "../main/display_view.h"

static void check_text(const char *text, unsigned scale)
{
    assert((6 * strlen(text) - 1) * scale <= LCD_WIDTH);
    for (; *text; ++text) {
        unsigned g = (unsigned)*text - ' ';
        assert(g < sizeof(font) / sizeof(font[0]));
        if (*text != ' ') assert(memcmp(font[g], font[0], 5));
    }
}

int main(void)
{
    assert(LCD_TOP + 3 * LCD_CARD == LCD_HEIGHT);
    for (int face = FACE_WAIT; face <= FACE_FAULT; ++face) {
        uint16_t row[LCD_WIDTH + 2] = {0};
        for (int t = 0; t < IDLE_PERIOD; ++t) {
            face_frame_t frame = idle_frame(face, t);
            if (face >= FACE_ARMED)
                assert(!frame.left && !frame.right && !frame.gaze && !frame.blink);
            else {
                frame.centivolts = 409;
                frame.charging = true;
            }
            for (int y = 0; y < LCD_TOP; ++y) {
                draw_row(row+1, y, NULL, frame);
                assert(!row[0] && !row[LCD_WIDTH+1]);
            }
        }
    }
#if STICK_LAN_MOTION
    const char *states[] = {"NO SESSION","CONNECTED","ARMED","TORQUE ON","STOPPING","TORQUE OFF","ENDED",
                            "A HELD","PRELOAD","ENABLING"};
    const char *errors[] = {"POSE","GOAL","LIMIT","TORQUE","VOLTAGE","TEMP","HEALTH","CONFIG",
                            "WATCHDOG","PWM","READ","USB","TIMEOUT","PRECHECK","A CANCEL",
                            "LINK LOST","NETWORK","GUARD"};
    for (unsigned i=0; i<sizeof(errors)/sizeof(errors[0]); ++i) check_text(errors[i],2);
    lcd_relay_t old = {0}, next = {.state=states[0]};
    const face_t expected[] = {FACE_LOOK, FACE_READY, FACE_ARMED, FACE_ACTIVE,
        FACE_STOP, FACE_READY, FACE_READY, FACE_ARMED, FACE_ARMED, FACE_ARMED};
    for (unsigned j=0; j<sizeof(states)/sizeof(states[0]); ++j) {
        lcd_relay_t sample = {.ip=1, .state=states[j]};
        assert(relay_face(&sample,true)==expected[j]);
        sample.failure="TIMEOUT";
        assert(relay_face(&sample,false)==FACE_FAULT);
    }
    assert(relay_face(&next,true)==FACE_WAIT);
    char text[16];
    assert(relay_changes(&old,&next,false,false)==7);
    old=next;
    assert(relay_changes(&old,&next,false,false)==0);
    assert(relay_changes(&old,&next,false,true)==2);
    assert(!strcmp(relay_card(0,&next,false,text).value,"WAITING"));
    const uint8_t addr[] = {10,0,4,22};
    memcpy(&next.ip,addr,4);
    assert(relay_changes(&old,&next,false,false)==1);
    assert(!strcmp(relay_card(0,&next,false,text).value,"10.0.4.22"));
    old=next;
    next.state=states[1];
    assert(relay_changes(&old,&next,true,true)==4);
    old=next;
    next.failure="POSE";
    assert(relay_changes(&old,&next,true,true)==4);
    assert(!strcmp(relay_card(2,&next,true,text).label,"ERROR"));
    old=next;
    next.motor=13;
    assert(relay_changes(&old,&next,true,true)==4);
    assert(!strcmp(relay_card(2,&next,true,text).label,"ERROR ID13"));
    old=next;
    next.failure="TIMEOUT";
    assert(relay_changes(&old,&next,true,true)==4);
    next.ip=UINT32_MAX;
    assert(!strcmp(relay_card(0,&next,false,text).value,"255.255.255.255"));
    for (unsigned j=0; j<sizeof(states)/sizeof(states[0]); ++j) {
        next.state=states[j];
        for (unsigned motor=9; motor<=18; ++motor) {
            next.motor=motor;
            next.failure=motor==9 ? NULL : "TIMEOUT";
            for (unsigned i=0; i<3; ++i) {
                lcd_card_t card=relay_card(i,&next,j%2,text);
                check_text(card.label,2);
                check_text(card.value,i==0 ? 1 : 2);
                if (i==2) assert(!strcmp(card.value,next.failure ? next.failure : next.state));
                uint16_t row[LCD_WIDTH+2]={0};
                for (int y=0; y<LCD_CARD; ++y) {
                    draw_row(row+1,y,&card,idle_frame(relay_face(&next,j%2),0));
                    assert(!row[0] && !row[LCD_WIDTH+1]);
                    if(y==23) {
                        bool ink=false;
                        uint16_t c=(uint16_t)((card.color<<8)|(card.color>>8));
                        for (int x=1;x<=LCD_WIDTH;++x) ink |= row[x]==c;
                        assert(ink);
                    }
                }
            }
        }
    }
#else
    const char *values[] = {"IDLE", "READING", "LAST OK", "LAST ERR"};
    for (int bits = 0; bits < 16; ++bits) {
        lcd_card_t card[3];
        for (unsigned i = 0; i < 3; ++i) {
            card[i] = card_for(i, bits & 1, bits & 2, bits >> 2);
            check_text(card[i].label, 2);
            check_text(card[i].value, 2);
        }
        assert(!strcmp(card[0].value, bits & 1 ? "JOINED" : "WAITING"));
        assert(!strcmp(card[1].value, bits & 2 ? "READY" : "WAITING"));
        assert(!strcmp(card[2].value, values[bits >> 2]));
        uint16_t row[LCD_WIDTH + 2] = {0};
        for (int y = -LCD_TOP; y < LCD_HEIGHT - LCD_TOP; ++y) {
            draw_row(&row[1], y < 0 ? y + LCD_TOP : y % LCD_CARD, y < 0 ? NULL : &card[y / LCD_CARD], idle_frame(FACE_WAIT,0));
            assert(!row[0] && !row[LCD_WIDTH + 1]);
        }
    }
#endif
}

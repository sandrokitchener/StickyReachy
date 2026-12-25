#pragma once
// Active position writes only. All calls hold the motor bus mutex.
// No timers or synthetic keepalives can extend the original command lease.
enum { PLAYOUT_MS = 25, PLAYOUT_SLOTS = 12 };
_Static_assert(PLAYOUT_MS < (int)MOTION_FRAME_MS, "Allow dispatch margin");

typedef struct {
    motion_stamp_t stamp;
    uint8_t groups, size, frame[MOTION_POSE_BYTES];
} playout_goal_t;

typedef struct {
    playout_goal_t goals[PLAYOUT_SLOTS];
    unsigned count, delivered, skipped;
    uint32_t dispatch_sequence;
    // v3 streams full poses. The previous delivered knot is only an
    // interpolation origin. It can never independently authorize a write.
    bool local, have_origin, sampled;
    bool paused, blending, recheck_edge;
    uint32_t blend_start, pauses;
    uint16_t anchor[RELAY_IDS];
    uint32_t origin_ms, sampled_ms;
    unsigned samples, steps;
    uint16_t origin[RELAY_IDS];
    uint8_t feedback[15*RELAY_IDS]; // nine verified position status packets
} playout_t;

static void playout_remove(playout_t *q, unsigned i)
{
    --q->count;
    memmove(q->goals+i, q->goals+i+1, (q->count-i)*sizeof(q->goals[0]));
}

// Prefer the latest target if a group outruns the USB worker. A full-pose
// packet supersedes every group, a partial update never replaces a full pose.
static bool playout_push(playout_t *q, motion_stamp_t stamp, uint8_t groups,
                         const uint8_t *frame, size_t n)
{
    if (!groups || !frame || n > MOTION_POSE_BYTES) return false;
    for (unsigned i=0; i<q->count; ++i) {
        const playout_goal_t *prior = &q->goals[i];
        if ((prior->groups & groups) && stamp.issued_ms-prior->stamp.issued_ms > INT32_MAX)
            return false;
    }
    if (q->count == PLAYOUT_SLOTS) {
        // Four possible masks. A duplicate always exists in a full queue.
        unsigned i=0;
        for (; i<q->count; ++i) {
            unsigned j=i+1;
            while (j<q->count && q->goals[j].groups != q->goals[i].groups) ++j;
            if (j<q->count) break;
        }
        if (i == q->count) return false;
        playout_remove(q,i);
        ++q->skipped;
    }
    playout_goal_t *goal = &q->goals[q->count++];
    goal->stamp = stamp;
    goal->groups = groups;
    goal->size = n;
    memcpy(goal->frame,frame,n);
    return true;
}

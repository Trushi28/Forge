#include "macro.h"
#include <string.h>

void macro_start(Macro *m) {
    m->recording = true;
    m->overflow = false;
    m->rec_len = 0;
}

int macro_stop(Macro *m) {
    if (!m->recording) return m->len;
    m->recording = false;
    if (m->rec_len > 0) {
        memcpy(m->keys, m->rec, (size_t)m->rec_len * sizeof(int));
        m->len = m->rec_len;
    }
    return m->rec_len;
}

bool macro_record(Macro *m, int key) {
    if (!m->recording || macro_playing(m)) return true;
    if (m->rec_len >= MACRO_MAX_KEYS) {
        m->overflow = true;
        macro_stop(m);
        return false;
    }
    m->rec[m->rec_len++] = key;
    return true;
}

bool macro_play(Macro *m, int times) {
    if (m->len <= 0 || macro_playing(m) || m->recording) return false;
    if (times < 1) times = 1;
    /* Capped before multiplying: len * times can pass 2^31, and long is 32
       bits on Windows. */
    long total;
    if (times > MACRO_MAX_REPLAY / m->len) total = (long)(MACRO_MAX_REPLAY / m->len) * m->len;
    else total = (long)m->len * times;
    if (total <= 0) return false;
    m->queue_left = total;
    m->queue_pos = 0;
    return true;
}

bool macro_playing(const Macro *m) { return m->queue_left > 0; }

int macro_next(Macro *m) {
    if (m->queue_left <= 0 || m->len <= 0) return 0;
    int key = m->keys[m->queue_pos];
    m->queue_pos = (m->queue_pos + 1) % m->len;
    m->queue_left--;
    return key;
}

void macro_cancel(Macro *m) {
    m->queue_left = 0;
    m->queue_pos = 0;
}

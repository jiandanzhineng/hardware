#pragma once

#include <stdbool.h>
#include <stdint.h>

#define SK02_GAME_TTL_S 30

typedef enum {
    SK02_IGNORE,
    SK02_MONITOR,
    SK02_RELEASE,
} sk02_guard_decision_t;

/* A liveness notification is never a start command. In particular, check
 * the deadline here too: the control task may not have run since expiry. */
static inline sk02_guard_decision_t sk02_guard_decide(
    double command, int64_t now, int64_t deadline, bool active, bool pending)
{
    if (command == 0 || (deadline > 0 && now >= deadline)) return SK02_RELEASE;
    if (command == 1 && !active && deadline > 0) return SK02_RELEASE;
    if (pending) return SK02_IGNORE;
    if ((command == 1 && !active) || (command == 2 && active)) return SK02_MONITOR;
    return SK02_IGNORE;
}

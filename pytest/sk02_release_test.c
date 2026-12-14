#include <assert.h>
#include "../components/base_device/include/sk02_release.h"

int main(void)
{
    const int64_t deadline = (int64_t)SK02_GAME_TTL_S * 1000000;
    assert(sk02_guard_decide(1, 0, 0, false, false) == SK02_MONITOR);
    assert(sk02_guard_decide(2, deadline - 1, deadline, true, false) == SK02_MONITOR);
    assert(sk02_guard_decide(2, deadline, deadline, true, false) == SK02_RELEASE);
    assert(sk02_guard_decide(2, deadline + 1, deadline, true, false) == SK02_RELEASE);
    assert(sk02_guard_decide(2, deadline + 1, 0, false, false) == SK02_IGNORE);
    assert(sk02_guard_decide(1, 1, deadline, false, false) == SK02_RELEASE);
    assert(sk02_guard_decide(1, 1, deadline, true, false) == SK02_IGNORE);
    assert(sk02_guard_decide(1, 1, 0, false, true) == SK02_IGNORE);
    assert(sk02_guard_decide(0, 1, deadline, true, false) == SK02_RELEASE);
    assert(sk02_guard_decide(1.5, 1, 0, false, false) == SK02_IGNORE);
    return 0;
}

"""Execute the firmware ANCS silence watchdog on the host, without sleeps."""
from pathlib import Path
import shutil
import subprocess
import pytest

ROOT = Path(__file__).resolve().parents[2]


def test_ancs_watchdog_executes_with_virtual_time(tmp_path):
    compiler = shutil.which("cc") or shutil.which("gcc")
    if compiler is None:
        pytest.skip("host C compiler is unavailable; CI requires GCC")
    source = tmp_path / "watchdog.c"
    source.write_text(r'''
#include <assert.h>
#include <stdint.h>
#include "ancs_watchdog.h"

int main(void) {
    ancs_watchdog_t w;
    ancs_watchdog_init(&w);

    /* Disarmed until armed by a ready session. */
    assert(!ancs_watchdog_due(&w, 1000U));

    ancs_watchdog_arm(&w, 1000U);
    const uint64_t due = 1000U + ANCS_WATCHDOG_SILENCE_MS;

    /* Not due before the window elapses. */
    assert(!ancs_watchdog_due(&w, due - 1U));

    /* Events refresh the deadline: silence restarts from the last push. */
    ancs_watchdog_note_event(&w, 500000U);
    assert(!ancs_watchdog_due(&w, due));           /* moved to 500000+SILENCE */
    const uint64_t due2 = 500000U + ANCS_WATCHDOG_SILENCE_MS;
    assert(ancs_watchdog_due(&w, due2));           /* round 1 fires */

    /* Firing re-arms for the next round (no double-fire at same instant). */
    assert(!ancs_watchdog_due(&w, due2));
    const uint64_t due3 = due2 + ANCS_WATCHDOG_SILENCE_MS;
    assert(ancs_watchdog_due(&w, due3));           /* round 2 fires */

    /* Round 3 fires and exhausts the budget. */
    assert(ancs_watchdog_due(&w, due3 + ANCS_WATCHDOG_SILENCE_MS));
    assert(w.exhausted);
    /* Exhausted: never fires again until a healthy session clears it. */
    assert(!ancs_watchdog_due(&w, due3 + 10ULL * ANCS_WATCHDOG_SILENCE_MS));

    /* Disconnect mid-streak: disarm keeps rounds, no firing while disarmed. */
    ancs_watchdog_init(&w);
    ancs_watchdog_arm(&w, 0U);
    ancs_watchdog_disarm(&w);
    assert(!ancs_watchdog_due(&w, 10ULL * ANCS_WATCHDOG_SILENCE_MS));
    assert(w.rounds == 0U);

    /* A healthy ready session clears the whole streak. */
    ancs_watchdog_init(&w);
    ancs_watchdog_arm(&w, 0U);
    (void)ancs_watchdog_due(&w, ANCS_WATCHDOG_SILENCE_MS);   /* round 1 */
    (void)ancs_watchdog_due(&w, 2ULL * ANCS_WATCHDOG_SILENCE_MS); /* round 2 */
    assert(w.rounds == 2U && !w.exhausted);
    ancs_watchdog_note_healthy(&w);
    assert(w.rounds == 0U && !w.exhausted && w.silence_deadline_ms == 0U);
    ancs_watchdog_arm(&w, 0U);
    assert(ancs_watchdog_due(&w, ANCS_WATCHDOG_SILENCE_MS)); /* fresh budget */
    return 0;
}
''')
    exe = tmp_path / "watchdog"
    subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(ROOT / "components/ancs_client/include"),
                    str(ROOT / "components/ancs_client/ancs_watchdog.c"),
                    str(source), "-o", str(exe)],
                   check=True, capture_output=True, text=True)
    subprocess.run([str(exe)], check=True, capture_output=True, text=True)

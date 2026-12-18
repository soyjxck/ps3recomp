/* The choice in rsx_draw_engine.c's eng_motion_prev: a mesh drawn several
 * times keeps its own last place when a neighbour's is only a hair nearer,
 * and takes the nearest when the same turn is now a different prop.
 * Build: cc -I.. -o test_object_motion_pair test_object_motion_pair.c && ./test_object_motion_pair
 */
#include "rsx_object_motion.h"
#include <stdio.h>

static int g_fail;

static void expect(int cond, const char* what)
{
    if (cond) return;
    fprintf(stderr, "FAIL %s\n", what);
    g_fail++;
}

/* One frame of the engine's choice, with distances already measured.
 * same_d is this draw's turn; best_d is the nearest other turn (or the same
 * one, when it is the nearest). Returns 1 when the same turn is kept. */
static int kept(float same_d, float best_d)
{
    return rsx_motion_keep_turn(same_d, best_d);
}

int main(void)
{
    /* Two fragments against each other. This one moved 0.2; the neighbour's
     * last place is 0.1 away, so the nearest pairing would swap them. */
    expect(kept(0.20f, 0.10f), "a pile keeps its own last place");
    /* The camera changed the draw order: this turn's last place is another
     * prop, many units off, and the real one is the nearest. */
    expect(!kept(20.0f, 0.20f), "a reordered prop takes the nearest");
    /* The same turn is the nearest. */
    expect(kept(0.20f, 0.20f), "the same turn when it is the nearest");
    /* On the margin it is still this prop; just past it, it is not. */
    expect(!kept(4.0f, 0.0f), "exact match beats the margin");
    expect(kept(0.0f, 0.0f), "identical turns");
    expect(kept(5.0f, 1.0f), "on the margin");
    expect(!kept(5.01f, 1.0f), "past the margin");
    /* A not-a-number is not a place to keep. */
    expect(!kept(0.0f / 0.0f, 0.0f), "a not-a-number does not win");

    /* The swap the nearest pairing does every frame, and this choice does not.
     * Last frame A sat at 0 and B at 0.30. Now A is at 0.20 and B at 0.25:
     * each is closer to the other's last place. */
    {
        const float a_own = 0.20f, a_other = 0.10f;   /* |0.20-0| and |0.20-0.30| */
        const float b_own = 0.05f, b_other = 0.25f;   /* |0.25-0.30| and |0.25-0| */
        expect(a_other < a_own, "nearest would give A the neighbour's place");
        expect(kept(a_own, a_other), "A stays A");
        expect(kept(b_own, b_own < b_other ? b_own : b_other), "B stays B");
        /* Next frame they have settled, still overlapping. The nearest would
         * swap again if each step crossed the midpoint; staying on the turn
         * does not. */
        expect(kept(0.15f, 0.12f), "the next frame does not swap them back");
    }

    /* Settled at those places: A at 0.20, B at 0.25, so the last places are
     * 0.05 apart. A later frame draws them in the other order. This prop has
     * not moved, so its own last constants are the nearest (distance 0) and
     * the same turn is the neighbour. That gap is inside the margin, and
     * inside the 0.10 the moving frame above needs (0.20 against 0.10). */
    {
        const float own = 0.0f;
        const float neighbour = 0.25f - 0.20f;
        expect(neighbour <= own + RSX_MOTION_TURN_MARGIN, "the settled neighbour sits inside the margin");
        expect(!kept(neighbour, own), "a settled reorder does not take the neighbour");
    }

    if (g_fail) {
        fprintf(stderr, "%d failed\n", g_fail);
        return 1;
    }
    printf("object motion pairing: pile stays, reorder takes the nearest\n");
    return 0;
}

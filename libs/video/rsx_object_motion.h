/* Pairing one draw of a mesh with the draw it was last frame, for object
 * motion (rsx_draw_engine.c).
 *
 * Several draws of one mesh in a frame (a row of the same prop, or the
 * swords, box fragments and coins that pile up once they fall) are told
 * apart by their turn. The nearest last-frame constants are the right
 * partner when the camera has changed the draw order: the same turn is then
 * a different prop, and pairing with it makes this one jump from that
 * prop's place. The nearest alone is wrong for two props that sit against
 * each other. Each is then a hair closer to the other's last place than to
 * its own, the choice swaps every frame, and an upscaler or frame generation
 * pulls the prop there and back -- it shivers in and out (dod3-recomp
 * issue #60).
 *
 * The same turn is kept when its constants are within RSX_MOTION_TURN_MARGIN
 * of the nearest, in the summed absolute difference of the vertex constants.
 * That hair is inside the margin. A turn that is now another prop is farther
 * than the margin, and the nearest is used.
 */
#ifndef PS3RECOMP_RSX_OBJECT_MOTION_H
#define PS3RECOMP_RSX_OBJECT_MOTION_H

#define RSX_MOTION_TURN_MARGIN 4.0f

static inline int rsx_motion_keep_turn(float turn_d, float best_d)
{
    return turn_d <= best_d + RSX_MOTION_TURN_MARGIN;
}

#endif

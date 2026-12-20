/* Windows-only AI raider playtest. The raider is a separate field actor: Local Ghost tracks stay visual-only. */
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

#include "common.h"
#include "cdload.h"
#include "fieldstg.h"
#include "fightstg.h"
#include "gamestate.h"
#include "message.h"
#include "heap.h"
#include "pad.h"
#include "records.h"

#include "definitive.h"
#include "port_runtime.h"

extern FieldstgActor *fieldstg_actor_create(s32 id, s32 type, s32 vram, FieldstgPlacedActor *placed);
extern void fieldstg_actor_set_move(FieldstgActor *actor, s32 pad_dir);
extern void fieldstg_start_battle(s32 battle);
extern s32 port_inn_save_screen(s32 map);
extern int dw3_velvet_in_room(void);
extern void port_log(const char *fmt, ...);
#ifdef PC_PORT
extern int port_audio_music_start(const char *path);
#endif

#define RAIDER_MAP_UNUSED (-1)
#ifdef __ANDROID__
#define RAIDER_INTERVAL_SECONDS 600 /* Android test cadence: 10 minutes */
#else
#define RAIDER_INTERVAL_SECONDS 1200 /* Windows/default global 20-minute invasion cadence */
#endif
#define RAIDER_PATH_SIDE 64
#define RAIDER_PATH_CELLS (RAIDER_PATH_SIDE * RAIDER_PATH_SIDE)
#define RAIDER_PATH_CELL_PIXELS 8
#define RAIDER_PATH_REFRESH_TICKS 30
#define RAIDER_BATTLE 1
#define RAIDER_BATTLE_STAGE 17
#define RAIDER_BATTLE_MUSIC 0x60880000
#define RAIDER_POOL_SIZE 15

FightstgEnemyRecord *def_raider_record(s32 id) {
    static FightstgEnemyRecord record;
    FightstgEnemyRecord *recs = (FightstgEnemyRecord *)cdload_module.files.get_file(0x1CF);
    RecordsDigimon *form;
    s32 i;

    if (records_state.battle != RAIDER_BATTLE || recs == NULL ||
        (form = def_form_record(id)) == NULL) {
        return NULL;
    }
    for (i = 0; recs[i].id != 0; i++) {
        if (recs[i].id == 382) {
            record = recs[i];
            record.id = (s16)id;
            record.name = form->name_id;
            record.type = form->type;
            record.item = 0;
            return &record;
        }
    }
    return NULL;
}

s32 def_raider_camera_model(s32 id) {
    return id == 381 && records_state.battle == RAIDER_BATTLE ? 382 : id;
}

static MessageWindow *raider_notice;
static s32 raider_notice_ticks;
static int raider_rush_float_in_progress;
static s16 raider_pool[RAIDER_POOL_SIZE];
static s32 raider_pool_count;

/* Galacticmon is a scripted finale opponent, not a valid random Raider form.
 * Keep all three records out of the pool, including when one is in the party. */
static int raider_is_galacticmon(s32 id) {
    return id == 442 || id == 466 || id == 467;
}

/* A compact dark-focused encounter pool. 381 is the dark Imperialdramon Paladin
 * reskin; its battle record is synthesized from 382 by def_raider_record(). */
static const s16 raider_dark_roster[] = {
    381, 382, 383, 444, 312, 37, 223, 217,
    170, 244, 302, 365, 236, 247,
};

static void raider_pool_add(s32 id) {
    s32 i;
    if (id <= 0 || raider_is_galacticmon(id)) return;
    for (i = 0; i < raider_pool_count; i++) {
        if (raider_pool[i] == id) return;
    }
    if (raider_pool_count < RAIDER_POOL_SIZE) {
        raider_pool[raider_pool_count++] = (s16)id;
    }
}

static void raider_pool_build(void) {
    FightstgEnemyRecord *recs = (FightstgEnemyRecord *)cdload_module.files.get_file(0x1CF);
    s32 i, j;

    raider_pool_count = 0;
    /* Keep the pool deliberately dark-focused instead of allowing every enemy record.
     * 381 uses 382's battle record through def_raider_record(). */
    for (i = 0; i < (s32)(sizeof(raider_dark_roster) / sizeof(raider_dark_roster[0])); i++) {
        s32 id = raider_dark_roster[i];
        int available = 0;
        if (recs != NULL) {
            for (j = 0; recs[j].id != 0; j++) {
                if (recs[j].id == (id == 381 ? 382 : id)) {
                    available = 1;
                    break;
                }
            }
        }
        if (available) raider_pool_add(id);
    }
    port_log("raider: built dark roster %d entries (Armageddemon, Diaboromon, Black forms, Ghoulmon; Mummymon excluded)",
             raider_pool_count);
}

/* Black Imperialdramon PM reskin (444) is a signature Raider encounter. Give it
 * four tickets while ordinary forms get one, without allowing duplicate slots. */
static s32 raider_pick_weighted(const s16 *rolled, s32 rolled_count) {
    s32 i, j, total = 0, ticket;
    for (i = 0; i < raider_pool_count; i++) {
        int used = 0;
        for (j = 0; j < rolled_count; j++) {
            if (rolled[j] == raider_pool[i]) { used = 1; break; }
        }
        if (!used) {
            total += (raider_pool[i] == 381 || raider_pool[i] == 383 || raider_pool[i] == 444 ||
                      raider_pool[i] == 312) ? 4 : (raider_pool[i] == 382 ? 2 : 1);
        }
    }
    if (total <= 0) return 0;
    ticket = pad_random.next() % total;
    for (i = 0; i < raider_pool_count; i++) {
        int used = 0;
        for (j = 0; j < rolled_count; j++) {
            if (rolled[j] == raider_pool[i]) { used = 1; break; }
        }
        if (used) continue;
        {
            s32 weight = (raider_pool[i] == 381 || raider_pool[i] == 383 || raider_pool[i] == 444 ||
                          raider_pool[i] == 312) ? 4 : (raider_pool[i] == 382 ? 2 : 1);
            if (ticket < weight) return i;
            ticket -= weight;
        }
    }
    return 0;
}

static void raider_indicator_draw(void) {
    GfxLayer *layer = gfx_module.funcs.get_layer(0x1004);
    POLY_F4 *p;
    const s32 w = 256, h = 36;
    s32 x = (320 - w) / 2;
    s32 y = (240 - h) / 2;
    if (raider_notice == NULL || layer == NULL) return;
    /* Dark red panel and four separate border strips, centered in the 320x240 game view. */
    p = gfx_module.funcs.get_packet();
    setPolyF4(p); setSemiTrans(p, 1); setRGB0(p, 72, 8, 16);
    setXY4(p, x, y, x+w, y, x, y+h, x+w, y+h);
    addPrim(layer->get_ot_entry(layer, 1), p); p++;
    setPolyF4(p); setRGB0(p, 255, 48, 56);
    setXY4(p, x, y, x+w, y, x, y+2, x+w, y+2);
    addPrim(layer->get_ot_entry(layer, 1), p); p++;
    setPolyF4(p); setRGB0(p, 255, 48, 56);
    setXY4(p, x, y+h-2, x+w, y+h-2, x, y+h, x+w, y+h);
    addPrim(layer->get_ot_entry(layer, 1), p); p++;
    setPolyF4(p); setRGB0(p, 255, 48, 56);
    setXY4(p, x, y, x+2, y, x, y+h, x+2, y+h);
    addPrim(layer->get_ot_entry(layer, 1), p); p++;
    setPolyF4(p); setRGB0(p, 255, 48, 56);
    setXY4(p, x+w-2, y, x+w, y, x+w-2, y+h, x+w, y+h);
    addPrim(layer->get_ot_entry(layer, 1), p); p++;
    gfx_module.funcs.set_packet(p);
}

static void raider_ascii_to_glyph(const char *s, u8 *out, s32 cap) {
    s32 n = 0;
    while (*s != '\0' && n + 3 < cap) {
        u8 c = (u8)*s++;
        if (c == ' ') { out[n++] = 1; out[n++] = 1; }
        else if (c >= '0' && c <= '9') out[n++] = (u8)(4 + c - '0');
        else if (c >= 'A' && c <= 'Z') out[n++] = (u8)(0x0E + c - 'A');
        else if (c >= 'a' && c <= 'z') out[n++] = (u8)(0x28 + c - 'a');
        else if (c == '!') { out[n++] = 1; out[n++] = 0x08; }
        else if (c == ':') { out[n++] = 1; out[n++] = 0x07; }
        else if (c == '-') { out[n++] = 1; out[n++] = 0x0D; }
    }
    out[n] = 0;
}

static void raider_notice_open(void) {
    static u8 text[64];
    raider_ascii_to_glyph("RED GHOST APPROACH", text, sizeof(text));
    raider_notice = message_create_window(0x1004, 1, 0xA0, 0x22);
    if (raider_notice != NULL) {
        raider_notice->set_ot_depth(raider_notice, 0);
        raider_notice->set_text(raider_notice, text, -1);
        /* `set_center` controls the transform pivot; measure the glyph run and move its right
         * anchor so the actual text, rather than the pivot, is centered in the panel. */
        raider_notice->measure(raider_notice, 1);
        raider_notice->set_pos(raider_notice, (s16)(160 + raider_notice->measured_width / 2), 120);
        raider_notice->set_palette(raider_notice, 1);
        raider_notice->set_center(raider_notice, 0, 0);
        raider_notice->set_semi_trans(raider_notice, 1);
        raider_notice_ticks = records_60hz ? 240 : 200;
    }
}

typedef struct RaiderState {
    FieldstgPlacedActor placed;
    FieldstgActor *actor;
    FieldstgActor *target;
    s32 map;
    s32 age_ticks;
    s32 interval_ticks;
    s32 chase_delay_ticks;
    s32 path_refresh_ticks;
    s32 waypoint_x;
    s32 waypoint_y;
    s32 waypoint_valid;
    s32 waypoint_target_x;
    s32 waypoint_target_y;
    s32 waypoint_stuck_ticks;
    s32 waypoint_last_x;
    s32 waypoint_last_y;
    s32 waypoint_axis;
    s32 active;
    s32 spawned_once;
    s32 map_rejoin_pending;
    s32 inn_suppressed;
    s32 battle_paused;
} RaiderState;

static RaiderState raider = { .map = RAIDER_MAP_UNUSED };
static s32 raider_state_probe_count;
static s32 raider_run_probe_count;
static s32 raider_path_probe_count;
static s32 raider_collision_probe_count;
static s32 raider_frame_probe_count;
static int raider_wait_ticks(void);
static int raider_lifetime_ticks(void);

static int raider_path_cell_open(s32 origin_x, s32 origin_y, s32 width, s32 height, s32 x, s32 y) {
    FieldstgPos p;
    static const s8 clearance[9][2] = {
        { 0, 0 }, { -6, 0 }, { 6, 0 }, { 0, -6 }, { 0, 6 },
        { -6, -6 }, { 6, -6 }, { -6, 6 }, { 6, 6 },
    };
    s32 i;
    if (x < 0 || y < 0 || x >= width || y >= height) return 0;
    p.x = (origin_x + x) * RAIDER_PATH_CELL_PIXELS + RAIDER_PATH_CELL_PIXELS / 2;
    p.y = (origin_y + y) * RAIDER_PATH_CELL_PIXELS + RAIDER_PATH_CELL_PIXELS / 2;
    /* BFS cells must fit the Raider's collision probes, not merely its center point. */
    for (i = 0; i < 9; i++) {
        FieldstgPos sample = { p.x + clearance[i][0], p.y + clearance[i][1] };
        if (sample.x < 0 || sample.y < 0 ||
            sample.x >= fieldstg_attr.width * 128 || sample.y >= fieldstg_attr.height * 128 ||
            fieldstg_attr.get(gamestate_data.attr_layer, &sample) == 0) {
            return 0;
        }
    }
    return 1;
}

static int raider_spawn_point_open(const FieldstgPos *p) {
    static const s8 clearance[9][2] = {
        { 0, 0 }, { -6, 0 }, { 6, 0 }, { 0, -6 }, { 0, 6 },
        { -6, -6 }, { 6, -6 }, { -6, 6 }, { 6, 6 },
    };
    s32 i;
    if (p == NULL || p->x < 0 || p->y < 0 ||
        p->x >= fieldstg_attr.width * 128 || p->y >= fieldstg_attr.height * 128) return 0;
    /* Do not use fieldstg_attr.is_free here. It also rejects scripted field spots,
     * and the inn-exit map can mark the whole nearby area as a spot even though the
     * terrain is walkable. The Raider is spawned away from the player and normal
     * actor collision handles any actual actor overlap afterward. */
    for (i = 0; i < 9; i++) {
        FieldstgPos sample = { p->x + clearance[i][0], p->y + clearance[i][1] };
        if (sample.x < 0 || sample.y < 0 ||
            sample.x >= fieldstg_attr.width * 128 || sample.y >= fieldstg_attr.height * 128 ||
            fieldstg_attr.get(gamestate_data.attr_layer, &sample) == 0) return 0;
    }
    return 1;
}

/* Inn exits and narrow map entrances can have every hand-picked offset blocked. Search
 * outward on the collision grid so the Raider can still appear nearby instead of silently
 * waiting for the next cadence. Start four cells away to avoid placing it on the player. */
static int raider_find_spawn_point(FieldstgActor *player, FieldstgPos *out) {
    s32 radius, dx, dy;
    if (player == NULL || out == NULL) return 0;
    for (radius = 4; radius <= 32; radius++) {
        for (dy = -radius; dy <= radius; dy++) {
            for (dx = -radius; dx <= radius; dx++) {
                FieldstgPos candidate;
                if (abs(dx) + abs(dy) != radius) continue;
                candidate.x = player->pixel_pos.x + dx * RAIDER_PATH_CELL_PIXELS;
                candidate.y = player->pixel_pos.y + dy * RAIDER_PATH_CELL_PIXELS;
                if (raider_spawn_point_open(&candidate)) {
                    *out = candidate;
                    port_log("raider: fallback spawn tile at %d,%d radius=%d", candidate.x, candidate.y,
                             radius);
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Bounded 4-way BFS over the map's 8-pixel collision cells. Centering a 64x64 window on the
 * pursuer keeps the search cheap; when the target is farther away, the next edge of the window
 * becomes a waypoint and the search recenters as the Raider advances. */
static int raider_find_waypoint(FieldstgActor *actor, FieldstgActor *target, s32 *out_x, s32 *out_y) {
    static s16 previous[RAIDER_PATH_CELLS];
    static u16 queue[RAIDER_PATH_CELLS];
    static const s8 step_x[4] = { 1, -1, 0, 0 };
    static const s8 step_y[4] = { 0, 0, 1, -1 };
    s32 map_w = fieldstg_attr.width * 16;
    s32 map_h = fieldstg_attr.height * 16;
    s32 start_x = actor->pixel_pos.x / RAIDER_PATH_CELL_PIXELS;
    s32 start_y = actor->pixel_pos.y / RAIDER_PATH_CELL_PIXELS;
    s32 target_x = target->pixel_pos.x / RAIDER_PATH_CELL_PIXELS;
    s32 target_y = target->pixel_pos.y / RAIDER_PATH_CELL_PIXELS;
    s32 width, height, origin_x, origin_y, sx, sy, gx, gy;
    s32 start, goal, head = 0, tail = 0, i;

    if (map_w <= 0 || map_h <= 0) return 0;
    width = map_w < RAIDER_PATH_SIDE ? map_w : RAIDER_PATH_SIDE;
    height = map_h < RAIDER_PATH_SIDE ? map_h : RAIDER_PATH_SIDE;
    origin_x = start_x - width / 2;
    origin_y = start_y - height / 2;
    if (origin_x < 0) origin_x = 0;
    if (origin_y < 0) origin_y = 0;
    if (origin_x > map_w - width) origin_x = map_w - width;
    if (origin_y > map_h - height) origin_y = map_h - height;
    sx = start_x - origin_x;
    sy = start_y - origin_y;
    gx = target_x - origin_x;
    gy = target_y - origin_y;
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx >= width) gx = width - 1;
    if (gy >= height) gy = height - 1;
    start = sy * width + sx;

    /* If the player's cell is not walkable (e.g. a narrow edge), select the closest open cell. */
    if (!raider_path_cell_open(origin_x, origin_y, width, height, gx, gy)) {
        s32 best = 0x7FFFFFFF, bx = -1, by = -1;
        for (i = 0; i < height; i++) {
            s32 x;
            for (x = 0; x < width; x++) {
                s32 distance = abs(x - gx) + abs(i - gy);
                if (distance < best && raider_path_cell_open(origin_x, origin_y, width, height, x, i)) {
                    best = distance; bx = x; by = i;
                }
            }
        }
        if (bx < 0) return 0;
        gx = bx; gy = by;
    }
    goal = gy * width + gx;
    if (start == goal) {
        *out_x = target->pixel_pos.x;
        *out_y = target->pixel_pos.y;
        return 1;
    }

    memset(previous, 0xFF, sizeof(previous));
    previous[start] = (s16)start;
    queue[tail++] = (u16)start;
    while (head < tail && previous[goal] < 0) {
        s32 current = queue[head++];
        s32 cx = current % width, cy = current / width;
        for (i = 0; i < 4; i++) {
            s32 nx = cx + step_x[i], ny = cy + step_y[i];
            s32 next;
            if (nx < 0 || ny < 0 || nx >= width || ny >= height ||
                !raider_path_cell_open(origin_x, origin_y, width, height, nx, ny)) continue;
            next = ny * width + nx;
            if (previous[next] >= 0) continue;
            previous[next] = (s16)current;
            queue[tail++] = (u16)next;
        }
    }
    /* The target may be across a wall, outside this search window, or on a cell that
     * cannot be reached from the Raider's side. Pick the closest cell the flood actually
     * reached so the next window can advance around the obstacle. */
    if (previous[goal] < 0) {
        s32 best = 0x7FFFFFFF;
        goal = -1;
        for (i = 0; i < tail; i++) {
            s32 cell = queue[i];
            s32 x = cell % width, y = cell / width;
            s32 distance;
            if (x != 0 && y != 0 && x != width - 1 && y != height - 1) continue;
            distance = abs(x - gx) + abs(y - gy);
            if (distance < best) {
                best = distance;
                goal = cell;
            }
        }
        /* On a small map, the reachable region may not touch the local search boundary. */
        if (goal < 0) {
            for (i = 0; i < tail; i++) {
                s32 cell = queue[i];
                s32 distance = abs(cell % width - gx) + abs(cell / width - gy);
                if (distance < best) {
                    best = distance;
                    goal = cell;
                }
            }
        }
    }
    if (goal < 0 || goal == start) return 0;
    /* Skip ahead to the third cell when possible. A one-cell waypoint makes the
     * runner start/stop and turn every few pixels, which looks like shaking even
     * though the route is valid. Keep the short waypoint near corners. */
    {
        s32 path_len = 1, steps;
        i = goal;
        while (previous[i] != start && previous[i] != i) {
            i = previous[i];
            path_len++;
        }
        if (previous[i] != start) return 0;
        steps = path_len > 3 ? path_len - 3 : 0;
        i = goal;
        while (steps-- > 0) i = previous[i];
    }
    *out_x = (origin_x + (i % width)) * RAIDER_PATH_CELL_PIXELS + RAIDER_PATH_CELL_PIXELS / 2;
    *out_y = (origin_y + (i / width)) * RAIDER_PATH_CELL_PIXELS + RAIDER_PATH_CELL_PIXELS / 2;
    return 1;
}

/* Run through the game's normal run movement and collision path; follow BFS waypoints around
 * walls instead of repeatedly steering directly into a blocked cell. */
static void raider_pursuit_control(FieldstgActor *actor) {
    s32 dx, dy, pad_dir = 0;

    actor->walk = 0;
    if (raider.target == NULL || raider.chase_delay_ticks > 0) {
        fieldstg_actor_set_move(actor, 0);
        return;
    }
    dx = raider.waypoint_x - actor->pixel_pos.x;
    dy = raider.waypoint_y - actor->pixel_pos.y;
    /* The field runner advances in fixed-size steps and can cross a 4-pixel
     * waypoint between frames. Use a small arrival dead-zone instead of
     * reversing direction around the waypoint. */
    if (raider.waypoint_valid && abs(dx) <= 6 && abs(dy) <= 6) {
        raider.waypoint_valid = 0;
        raider.waypoint_axis = 0;
    }
    if (raider.waypoint_valid && actor->pixel_pos.x == raider.waypoint_last_x &&
        actor->pixel_pos.y == raider.waypoint_last_y) {
        raider.waypoint_stuck_ticks++;
    } else {
        raider.waypoint_stuck_ticks = 0;
    }
    raider.waypoint_last_x = actor->pixel_pos.x;
    raider.waypoint_last_y = actor->pixel_pos.y;
    /* Keep a route stable while the target moves. Replanning every few frames makes a long
     * wall chase oscillate between two equally good edge cells. Replan after reaching the
     * waypoint, or when the target has moved substantially from the route's original goal. */
    if (!raider.waypoint_valid || (abs(dx) <= 4 && abs(dy) <= 4) ||
        abs(raider.target->pixel_pos.x - raider.waypoint_target_x) > 64 ||
        abs(raider.target->pixel_pos.y - raider.waypoint_target_y) > 64 ||
        raider.waypoint_stuck_ticks > RAIDER_PATH_REFRESH_TICKS) {
        raider.waypoint_valid = raider_find_waypoint(actor, raider.target, &raider.waypoint_x, &raider.waypoint_y);
        raider.waypoint_target_x = raider.target->pixel_pos.x;
        raider.waypoint_target_y = raider.target->pixel_pos.y;
        raider.waypoint_stuck_ticks = 0;
        dx = raider.waypoint_x - actor->pixel_pos.x;
        dy = raider.waypoint_y - actor->pixel_pos.y;
        /* Commit to one axis for this grid waypoint. Re-evaluating the smaller
         * delta every frame causes rapid left/right or up/down dithering at walls. */
        raider.waypoint_axis = abs(dx) >= abs(dy) ? 1 : 2;
        if (raider_path_probe_count++ < 96) {
            port_log("raider path: map=%X pos=%d,%d target=%d,%d waypoint=%d,%d valid=%d delta=%d,%d speed=%d size=%d,%d",
                     raider.map, actor->pixel_pos.x, actor->pixel_pos.y,
                     raider.target->pixel_pos.x, raider.target->pixel_pos.y,
                     raider.waypoint_x, raider.waypoint_y, raider.waypoint_valid,
                     dx, dy, actor->speed, actor->width, actor->height);
        }
    }
    if (!raider.waypoint_valid) {
        /* Entrances can be narrower than the clearance grid. Take one terrain-checked cardinal
         * step toward the player so the next frame can rebuild the route instead of idling. */
        FieldstgPos probe = actor->pixel_pos;
        dx = raider.target->pixel_pos.x - actor->pixel_pos.x;
        dy = raider.target->pixel_pos.y - actor->pixel_pos.y;
        if (abs(dx) >= abs(dy)) {
            probe.x += dx > 0 ? 8 : -8;
            if (dx != 0 && fieldstg_attr.get(gamestate_data.attr_layer, &probe) != 0) {
                pad_dir = dx > 0 ? 2 : 8;
            } else {
                probe = actor->pixel_pos;
                probe.y += dy > 0 ? 8 : -8;
                if (dy != 0 && fieldstg_attr.get(gamestate_data.attr_layer, &probe) != 0) {
                    pad_dir = dy > 0 ? 4 : 1;
                }
            }
        } else {
            probe.y += dy > 0 ? 8 : -8;
            if (dy != 0 && fieldstg_attr.get(gamestate_data.attr_layer, &probe) != 0) {
                pad_dir = dy > 0 ? 4 : 1;
            } else {
                probe = actor->pixel_pos;
                probe.x += dx > 0 ? 8 : -8;
                if (dx != 0 && fieldstg_attr.get(gamestate_data.attr_layer, &probe) != 0) {
                    pad_dir = dx > 0 ? 2 : 8;
                }
            }
        }
        fieldstg_actor_set_move(actor, pad_dir);
        return;
    }
    /* Stay on the committed axis until it is aligned, then take the other axis. */
    if (raider.waypoint_axis == 1 && abs(dx) <= 2) raider.waypoint_axis = 2;
    if (raider.waypoint_axis == 2 && abs(dy) <= 2) raider.waypoint_axis = 1;
    if (raider.waypoint_axis == 1) {
        if (dx > 2) pad_dir = 2;
        else if (dx < -2) pad_dir = 8;
    } else {
        if (dy > 2) pad_dir = 4;
        else if (dy < -2) pad_dir = 1;
    }
    fieldstg_actor_set_move(actor, pad_dir);
}

void def_raider_collision_log(FieldstgActor *actor, s32 attempted_x, s32 attempted_y) {
    FieldstgPos attempted;
    s32 attr = -1;
    if (actor == NULL || raider_collision_probe_count++ >= 96) return;
    attempted.x = attempted_x >> 8;
    attempted.y = attempted_y >> 8;
    if (attempted.x >= 0 && attempted.y >= 0 &&
        attempted.x < fieldstg_attr.width * 128 && attempted.y < fieldstg_attr.height * 128) {
        attr = fieldstg_attr.get(gamestate_data.attr_layer, &attempted);
    }
    port_log("raider collision: map=%X dir=%d speed=%d from-attempt=%d,%d corrected=%d,%d attr=%d size=%d,%d",
             raider.map, actor->dir, actor->speed, attempted.x, attempted.y,
             actor->pos.x >> 8, actor->pos.y >> 8,
             attr, actor->width, actor->height);
}

static int raider_wait_ticks(void) {
    return records_60hz != 0 ? 120 : 100;
}

static int raider_lifetime_ticks(void) {
    return records_60hz != 0 ? 10800 : 9000;
}

static int raider_interval_ticks(void) {
    return RAIDER_INTERVAL_SECONDS * (records_60hz != 0 ? 60 : 50);
}

static int raider_enabled(void) {
    const char *enabled = getenv("DW3_RAIDER_TEST");
    return enabled != NULL && enabled[0] != '\0' && strcmp(enabled, "0") != 0;
}

static int raider_velvet_blocked(s32 map) {
    return map == 0x20F || dw3_velvet_in_room();
}

/* Velvet Room replaces field actors and runs story transitions of its own. Drop any
 * stale Raider state there and never carry the invasion into the room. */
static void raider_suppress_velvet(s32 map) {
    int had_raider = raider.active || raider.actor != NULL || raider_notice != NULL;
    if (raider.map == map) {
        if (raider.actor != NULL) heap_objects.stop((Object *)raider.actor);
        if (raider_notice != NULL) heap_objects.stop((Object *)raider_notice);
    }
    raider.actor = NULL;
    raider_notice = NULL;
    raider_notice_ticks = 0;
    raider.active = 0;
    raider.target = NULL;
    raider.waypoint_valid = 0;
    raider.map_rejoin_pending = 0;
    raider.battle_paused = 0;
    raider.map = map;
    if (had_raider) port_log("raider: suppressed in Velvet Room on map 0x%X", map);
}

int def_raider_is_actor(const void *actor) {
    return raider.active && actor != NULL && actor == raider.actor;
}

int def_raider_battle_active(void) {
    return records_state.battle == RAIDER_BATTLE;
}

static void raider_remove_actor(void) {
    if (raider.actor != NULL) {
        heap_objects.stop((Object *)raider.actor);
    }
    raider.actor = NULL;
}

static void raider_end(void) {
    raider_remove_actor();
    raider.active = 0;
    raider.age_ticks = 0;
    raider.target = NULL;
    raider.battle_paused = 0;
}

/* Battle setup tears down the field manager immediately. Do not stop the standalone actor
 * from inside that same field callback: let the battle/map heap transition reclaim it. */
static void raider_disarm_for_battle(void) {
    raider.actor = NULL;
    raider.active = 0;
    raider.target = NULL;
    raider.waypoint_valid = 0;
    raider.battle_paused = 0;
    if (raider_notice != NULL) {
        /* The field heap is about to be replaced by battle setup; avoid stopping another heap
         * object from inside this callback and simply drop the pointer. */
        raider_notice = NULL;
        raider_notice_ticks = 0;
    }
}

/* Any battle can replace the FIELDSTG heap before the player returns from the
 * results screen. Drop the standalone Raider before that transition so the
 * next field frame never tries to run a stale actor pointer. The Raider's own
 * battle already disarms itself before calling fieldstg_start_battle(). */
void def_raider_battle_prepare(int battle) {
#ifdef PC_PORT
    if (battle == RAIDER_BATTLE) {
        port_audio_music_start("audio/red-ghost-battle.mp3");
        return;
    }
#endif
    if (battle == RAIDER_BATTLE || raider_rush_float_in_progress) {
        return;
    }
    if (raider.active || raider.actor != NULL || raider_notice != NULL) {
        /* Keep the invasion alive across a normal wild battle. FIELDSTG will
         * replace the field heap, so only discard pointers into that heap;
         * age_ticks and interval_ticks remain the global challenge clock. */
        port_log("raider: preserving invasion across battle %d (age=%d/%d)",
                 battle, raider.age_ticks, raider_lifetime_ticks());
        raider.actor = NULL;
        raider_notice = NULL;
        raider_notice_ticks = 0;
        raider.target = NULL;
        raider.waypoint_valid = 0;
        raider.map_rejoin_pending = raider.active;
        raider.battle_paused = 1;
    }
}

void def_raider_rush_float_begin(void) {
    raider_rush_float_in_progress = 1;
}

void def_raider_rush_float_end(void) {
    raider_rush_float_in_progress = 0;
}

static int raider_spawn(FieldstgActor *player, s32 map, s32 map_rejoin) {
    static const s16 offsets[8][2] = {
        { 48, 0 }, { -48, 0 }, { 0, 48 }, { 0, -48 },
        { 40, 32 }, { -40, 32 }, { 40, -32 }, { -40, -32 },
    };
    static const s16 rejoin_offsets[12][2] = {
        { 32, 0 }, { -32, 0 }, { 0, 32 }, { 0, -32 },
        { 40, 0 }, { -40, 0 }, { 0, 40 }, { 0, -40 },
        { 48, 0 }, { -48, 0 }, { 0, 48 }, { 0, -48 },
    };
    u8 used_vram[20] = { 0 };
    FieldstgPos p;
    s32 i, vram_place = -1;

    if (fieldstg_stage.vram_places == NULL) return 0;

    /* The player's actor and its three partners already own places 0..3. Map actors can use
     * any place, so find an actually free slot instead of aliasing the player's texture at 0. */
    for (i = 0; i < 100; i++) {
        Object *object = heap_objects.objects[i];
        if (object != NULL && object->kind == 5) {
            FieldstgActor *actor = (FieldstgActor *)object;
            ptrdiff_t place;
            if (actor->vram == NULL) continue;
            place = actor->vram - (fieldstg_stage.vram_places + 2);
            if (place >= 0 && place < 20) used_vram[place] = 1;
        }
    }
    for (i = 0; i < 20; i++) {
        FieldstgVramPlace *place = &fieldstg_stage.vram_places[i + 2];
        if (!used_vram[i] && (place->tpage_x != 0 || place->image_x != 0)) {
            vram_place = i;
            break;
        }
    }
    if (vram_place < 0) {
        port_log("raider: no free field sprite VRAM place on map 0x%X", map);
        return 0;
    }

    for (i = 0; i < (map_rejoin ? 12 : 8); i++) {
        p.x = player->pixel_pos.x + (map_rejoin ? rejoin_offsets[i][0] : offsets[i][0]);
        p.y = player->pixel_pos.y + (map_rejoin ? rejoin_offsets[i][1] : offsets[i][1]);
        if (raider_spawn_point_open(&p)) {
            break;
        }
    }
    if (i == (map_rejoin ? 12 : 8)) {
        if (!raider_find_spawn_point(player, &p)) {
            port_log("raider: no valid spawn tile near player on map 0x%X at %d,%d", map,
                     player->pixel_pos.x, player->pixel_pos.y);
            return 0;
        }
    }

    memset(&raider.placed, 0, sizeof(raider.placed));
    /* Actor ID 2 is the field's known-good base character sprite. The active player ID can be a
     * special party avatar whose scripts are not valid when instantiated as a placed NPC. */
    raider.placed.id = 2;
    raider.placed.vram_place = (s16)vram_place;
    raider.placed.x = (s16)p.x;
    raider.placed.y = (s16)p.y;
    raider.placed.dir = player->dir;
    raider.actor = fieldstg_actor_create(2, 1, vram_place, &raider.placed);
    if (raider.actor == NULL) {
        return 0;
    }
    raider.actor->pos.x = p.x << 8;
    raider.actor->pos.y = p.y << 8;
    raider.actor->pixel_pos = p;
    raider.actor->dir = player->dir;
    raider.actor->depth = player->depth;
    raider.actor->base.key2 = 1;
    raider.actor->control = raider_pursuit_control;
    raider.map = map;
    raider.chase_delay_ticks = map_rejoin ? (records_60hz ? 60 : 50) : raider_wait_ticks();
    raider.path_refresh_ticks = 0;
    raider.waypoint_valid = 0;
    raider.waypoint_target_x = p.x;
    raider.waypoint_target_y = p.y;
    raider.waypoint_stuck_ticks = 0;
    raider.waypoint_last_x = p.x;
    raider.waypoint_last_y = p.y;
    raider_path_probe_count = 0;
    raider_collision_probe_count = 0;
    port_log("raider: appeared on map 0x%X at %d,%d (sprite=%08X vram_place=%d)",
             map, p.x, p.y, (u32)raider.actor->sprite_file, vram_place);
    raider_notice_open();
    return 1;
}

static void raider_start_battle(void) {
    s16 rolled[3];
    int i;

    raider_pool_build();
    raider_disarm_for_battle();
    fieldstg_start_battle(RAIDER_BATTLE);
    if (!fieldstg_stage.battle_starting) {
        port_log("raider: battle setup failed");
        return;
    }
    for (i = 0; i < 3; i++) {
        int pick;
        if (raider_pool_count <= i) {
            rolled[i] = (s16)(i == 0 ? 381 : 382);
            continue;
        }
        pick = raider_pick_weighted(rolled, i);
        rolled[i] = raider_pool_count > 0 ? raider_pool[pick] : (s16)(i == 0 ? 381 : 382);
        records_state.enemies[i].digimon = rolled[i];
        records_state.enemies[i].level = (s16)(45 + (pad_random.next() % 8));
        records_state.enemies[i].hp = rolled[i] == 312 ? 6000 : 4200;
        records_state.enemies[i].mp = 1200;
        records_state.enemies[i].stat_scale = rolled[i] == 312 ? 24 : 16;
    }
    records_state.stage = RAIDER_BATTLE_STAGE;
    records_state.music = RAIDER_BATTLE_MUSIC;
    records_state.blocked[11] = 1; /* neither side can flee this challenge */
    port_log("raider: contact; battle pack %d/%d/%d, escape blocked", rolled[0], rolled[1], rolled[2]);
}

void def_raider_frame(void) {
    FieldstgActor *player;
    s32 map;
    s32 frame_ticks;

    if (!raider_enabled() || fieldstg_stage.menu_open || fieldstg_stage.event_running || fieldstg_stage.battle_starting
        || fieldstg_stage.title_shown || fieldstg_stage.actor_busy || gamestate_data.funcs.get_map == NULL) {
        return;
    }
    /* Pause the global three-minute clock through a normal battle and any
     * floating Rush results panel. Resume only after the field is interactive. */
    if (raider.battle_paused) {
        if (def_rush_panel_up()) {
            return;
        }
        raider.battle_paused = 0;
        port_log("raider: global clock resumed after battle (age=%d/%d)",
                 raider.age_ticks, raider_lifetime_ticks());
    }
    map = gamestate_data.funcs.get_map();
    if (raider_velvet_blocked(map)) {
        raider_suppress_velvet(map);
        return;
    }
    player = (FieldstgActor *)heap_objects.find(5, -1, 0);
    if (player == NULL) {
        return;
    }
    if (raider_frame_probe_count++ < 3) {
        port_log("raider: frame active map=0x%X player=%d,%d key1=0x%X interval=%d/%d active=%d",
                 map, player->pixel_pos.x, player->pixel_pos.y, player->base.key1,
                 raider.interval_ticks, raider_interval_ticks(), raider.active);
    }
    /* Actor 0x147 is the Submarimon riding form. Do not spawn or pursue on the
     * vehicle; the next normal field actor frame may resume the timer safely. */
    if (player->base.key1 == 0x147) {
        if (raider.active) raider_end();
        return;
    }
    raider.target = player;
    frame_ticks = gfx_module.funcs.get_frame_ticks();
    /* The challenge lifetime belongs to the invasion, not to a particular map actor. Tick it
     * before the inn/map early returns so map transitions and safe rooms cannot reset or freeze
     * the three-minute window. */
    if (raider.active && frame_ticks > 0) {
        raider.age_ticks += frame_ticks;
        if (raider.age_ticks >= raider_lifetime_ticks()) {
            port_log("raider: challenge window expired");
            raider_end();
            return;
        }
    }
    if (raider_notice != NULL && raider.map != map) {
        /* FIELDSTG may have replaced the heap before this callback gets to the
         * map bookkeeping below. Drop the old notice pointer first. */
        raider_notice = NULL;
        raider_notice_ticks = 0;
    }
    if (raider_notice != NULL) {
        raider_indicator_draw();
        if (fieldstg_stage.menu_open || fieldstg_stage.event_running || fieldstg_stage.battle_starting) {
            heap_objects.stop((Object *)raider_notice);
            raider_notice = NULL;
        } else {
            raider_notice = (MessageWindow *)heap_objects.try_run((Object *)raider_notice);
            if (raider_notice == NULL) {
                raider_notice_ticks = 0;
            } else {
                raider_notice_ticks -= frame_ticks;
            }
            if (raider_notice == NULL || raider_notice_ticks <= 0) {
                if (raider_notice != NULL) {
                heap_objects.stop((Object *)raider_notice);
                }
                raider_notice = NULL;
            }
        }
    }
    if (frame_ticks > 0 && raider.interval_ticks < raider_interval_ticks()) {
        raider.interval_ticks += frame_ticks;
        if (raider.interval_ticks > raider_interval_ticks()) {
            raider.interval_ticks = raider_interval_ticks();
        }
    }
    if (raider.map != map) {
        if (raider.active) {
            port_log("raider: following player to map 0x%X", map);
        }
        raider.map_rejoin_pending = raider.active;
        raider.actor = NULL; /* FIELDSTG replaced its object heap during the map transition. */
        /* The alert belongs to the previous field heap as well; never try to run
         * that stale message object after a map load. */
        raider_notice = NULL;
        raider_notice_ticks = 0;
        raider.map = map;
    }
    if (port_inn_save_screen(map) != 0) {
        if (!raider.inn_suppressed) {
            raider.inn_suppressed = 1;
            if (raider.active || raider.actor != NULL || raider_notice != NULL) {
                port_log("raider: inn safe room; invasion removed, cooldown restarted");
                raider_end();
                raider.interval_ticks = 0;
            }
        }
        return;
    }
    /* Leaving an inn does not force an encounter. The interval clock continued
     * while inside, so spawn immediately only if the 10/20-minute cooldown has
     * already completed; otherwise wait for its remaining time. */
    if (raider.inn_suppressed) {
        raider.inn_suppressed = 0;
        port_log("raider: inn exit; cooldown=%d/%d", raider.interval_ticks, raider_interval_ticks());
    }
    if (!raider.active) {
        if (raider.spawned_once && raider.interval_ticks < raider_interval_ticks()) {
            return;
        }
        raider.active = 1;
        raider.age_ticks = 0;
        raider.interval_ticks = 0;
        raider.spawned_once = 1;
    }
    if (raider.actor == NULL) {
        if (!raider_spawn(player, map, raider.map_rejoin_pending)) {
            /* A rejoin can briefly have no free VRAM slot or no valid entrance
             * tile while FIELDSTG finishes loading. Keep the invasion alive and
             * retry next frame instead of silently converting it into a 20-minute
             * cooldown. */
            if (raider.map_rejoin_pending) {
                port_log("raider: rejoin spawn deferred on map 0x%X", map);
                return;
            }
            raider.active = 0;
            return;
        }
        raider.map_rejoin_pending = 0;
    }
    /* FIELDSTG normally updates actors through FieldstgManagerData.actors/party children. The
     * Raider is created independently, so explicitly run its actor object once each field frame;
     * otherwise it stays in INIT forever and never loads frames or queues its draw callback. */
    raider.actor = (FieldstgActor *)heap_objects.try_run((Object *)raider.actor);
    if (raider.actor == NULL) {
        raider.active = 0;
        return;
    }
    if (raider.actor->base.state != OBJECT_STATE_RUN && raider_state_probe_count < 12) {
        raider_state_probe_count++;
        port_log("raider actor wait: state=%d sprite=%08X loading=%d frame=%08X size=%dx%d pos=%d,%d",
                 raider.actor->base.state, (u32)raider.actor->sprite_file,
                 cdload_module.is_loading(raider.actor->sprite_file >> 16),
                 raider.actor->frame_file, raider.actor->frame_w, raider.actor->frame_h,
                 raider.actor->pixel_pos.x, raider.actor->pixel_pos.y);
    } else if (raider.actor->base.state == OBJECT_STATE_RUN && raider_run_probe_count < 2) {
        raider_run_probe_count++;
        port_log("raider actor running: sprite=%08X frame=%08X size=%dx%d pos=%d,%d vram=%d,%d",
                 (u32)raider.actor->sprite_file, raider.actor->frame_file,
                 raider.actor->frame_w, raider.actor->frame_h,
                 raider.actor->pixel_pos.x, raider.actor->pixel_pos.y,
                 raider.actor->vram->image_x, raider.actor->vram->image_y);
    }
    if (raider.chase_delay_ticks > 0) {
        raider.chase_delay_ticks -= frame_ticks;
        if (raider.chase_delay_ticks < 0) raider.chase_delay_ticks = 0;
    }
    if (raider.chase_delay_ticks == 0 &&
        abs(player->pixel_pos.x - raider.actor->pixel_pos.x) <= 20 &&
        abs(player->pixel_pos.y - raider.actor->pixel_pos.y) <= 20) {
        raider_start_battle();
    }
}

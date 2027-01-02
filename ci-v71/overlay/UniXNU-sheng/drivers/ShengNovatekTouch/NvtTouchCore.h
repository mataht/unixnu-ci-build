// SPDX-License-Identifier: Apache-2.0
// Finger-touch processing for the NT36532E THP matrix: baseline, delta, peaks, centroid and slot tracking.
// Constants and axis mapping follow xiaomi-sheng-thp (Apache-2.0); see NOTICE. Plain C, no allocation.
#ifndef NVT_TOUCH_CORE_H
#define NVT_TOUCH_CORE_H
#include <stdint.h>
#include <stddef.h>

#define NVT_ROWS 40
#define NVT_COLUMNS 60
#define NVT_NODES (NVT_ROWS*NVT_COLUMNS)
#define NVT_SUPER_RESOLUTION 10
// Steps below 4 * NVT_FUZZ count as the positional noise of a resting or slow finger (jitter_*), in coordinate units (0.1 panel px).
#define NVT_FUZZ 60
// Reported positions are smoothed with an adaptive low-pass filter: its cutoff is NVT_MIN_CUTOFF_MHZ for a resting finger and rises by
// NVT_CUTOFF_PER_SPEED mHz for each coordinate unit per second of the finger's smoothed speed, so a still finger keeps its position
// through the centroid noise and a moving one is followed with a frame or two of lag. The speed itself is smoothed at NVT_SPEED_CUTOFF_MHZ.
// int-271: resting fingers wandered 5 px per frame (24 px at most). int-273: a lock that held a slow finger until it was 20 px away
// reported every slow movement as rests and 20 px jumps (330 unlocks for 171 strokes), and swipes that paused rarely opened the switcher.
#define NVT_FRAME_HZ 120
#define NVT_MIN_CUTOFF_MHZ 1000
#define NVT_CUTOFF_PER_SPEED 3   // mHz per (unit/s), halved: 1.5
#define NVT_SPEED_CUTOFF_MHZ 1000
// The centroid weighs a node by how far it is above this share of its blob's peak (percent), so the fringe nodes that come and go with
// noise do not pull the position around.
#define NVT_CENTROID_FLOOR 30
// Merge nearby maxima of a finger, preserving separate peaks assigned to established fingers.
#define NVT_MERGE_SPAN 2
// Grace for partial dropouts (8.3 ms per scan at 120 Hz). A quiet scan releases immediately.
#define NVT_HOLD_FRAMES 3
#define NVT_SLOTS 12
#define NVT_STARTUP_FRAMES 72
// Output axes (short axis follows rows, long axis follows columns), before any display orientation.
#define NVT_LONG_AXIS_MAX 30480
#define NVT_SHORT_AXIS_MAX 20320

#define NVT_NOISE_THRESHOLD 100
#define NVT_PEAK_THRESHOLD 220
#define NVT_DOWN_THRESHOLD 300
#define NVT_UP_THRESHOLD 220
#define NVT_COORDINATE_REDUCE 25
#define NVT_PALM_MIN_NODES 60
// Starting a new contact requires at least two coupled nodes above the noise floor so an isolated single-node or uncoupled channel spike
// from thermal drift cannot trigger a phantom tap.
#define NVT_MIN_ONSET_AREA 2
// The reference follows the panel only while nothing touches it. In a frame without a finger (new, reported or held through a
// dropout) and without a palm, every node moves 1/NVT_REFERENCE_RATE of its delta, at least one unit, towards its value. A node above
// the peak threshold that is no contact (a warm node, a single-node spike) does not stop this, so it cannot freeze the reference and
// grow into a contact; a rise as wide as a palm counts as one only from the peak threshold on. While something touches the panel the
// reference stays as it is, everywhere: a hand also changes nodes far from it, and a reference that follows them reads the change
// back as contacts when the hand lifts (ten contacts that never lifted, on hardware).
#define NVT_REFERENCE_RATE 32
// Frames without a finger or palm before the reference moves again (67 ms at 120 Hz; xiaomi-sheng-thp waits 8 frames as well): what
// a lifting finger still shows, or one coming back for a second tap, is not written into it.
#define NVT_REFERENCE_SETTLE 8

struct nvt_contact {
    int slot, tracking_id;
    int x, y;        // x along the long axis, y along the short axis, 0 .. max-1
    int peak, area, weight;
};

struct nvt_slot {
    int active, tracking_id, age, x, y;
    int rx, ry;      // the position last reported, after the filter (x, y stay raw: tracking uses them)
    long fx, fy;     // the filtered position, in 1/16 coordinate units
    long vx, vy;     // the smoothed speed, coordinate units per second
    int dx, dy;      // the last raw step per frame: tracking looks for the blob where the finger is heading
    int missed;      // consecutive frames without a matching blob (held while <= NVT_HOLD_FRAMES)
    int miss_reason; // why the first of those frames had no match (NVT_MISS_*)
};

// Why a tracked finger found no blob: none at all, the nearest beyond the tracking radius, below the up threshold, palm-sized, or already
// taken by another finger.
enum {NVT_MISS_NONE, NVT_MISS_FAR, NVT_MISS_WEAK, NVT_MISS_PALM, NVT_MISS_TAKEN, NVT_MISS_KINDS};

struct nvt_touch_core {
    int16_t reference[NVT_NODES];
    int have_reference;
    unsigned startup_count;
    int16_t startup[NVT_STARTUP_FRAMES][NVT_NODES];   // collected until the median reference is formed
    // Raw frame-to-frame movement of tracked contacts that moved less than 4 * NVT_FUZZ (a resting or slow finger): frames, summed
    // and largest step per axis, in coordinate units: the noise the filter has to cover. Smoothed: the reported steps of those frames,
    // summed and largest: what is left of that noise.
    unsigned long jitter_frames, jitter_sum;
    int jitter_max;
    unsigned long smoothed_sum;
    int smoothed_max;
    // Maxima folded into a stronger one within NVT_MERGE_SPAN nodes (one finger seen as two peaks).
    unsigned long merges;
    // Most maxima in one frame, frames with more maxima than the table holds (the weakest are dropped), and frames whose quiet nodes
    // moved the reference.
    unsigned long peaks_max, peak_overflows, reference_frames;
    // Fingers that went unseen and came back within NVT_HOLD_FRAMES, fingers lifted per miss reason, and frames by type (2 / 4).
    unsigned long holds_bridged, ends[NVT_MISS_KINDS], frames_by_type[2];
    // Frames since the last finger or palm, counted up to NVT_REFERENCE_SETTLE.
    unsigned quiet_frames;
    struct nvt_slot slots[NVT_SLOTS];
    // Scratch for nvt_touch_process: 19 KB, kept here because kernel threads have 16 KiB stacks (a stack probe in the
    // function prologue faulted on hardware when these were locals).
    int delta[NVT_NODES];
    int label[NVT_NODES];
    unsigned noise_frames, noise_clean_frames;
    int noise_isolated;
    unsigned noise_streak, ref_stall_frames, rebaselines, bg_phase;
    unsigned long stall_churn_base;
};

void nvt_touch_reset(struct nvt_touch_core *core);
void nvt_touch_rebaseline(struct nvt_touch_core *core);
// Feed one touch matrix (row-major, 40x60 int16). Returns the number of visible contacts written to out[0..max)
// (-1 while the startup baseline is collected or a widespread noise frame is suppressed). frame_type 2 = baseline frame.
int nvt_touch_process(struct nvt_touch_core *core, const int16_t *matrix, unsigned frame_type,
                      struct nvt_contact *out, int max);
// Edge compensation applied to a raw centroid coordinate.
int nvt_touch_map_edge_axis(int value, int maximum, int low_edge_bias);
// Row/column centre tables (before super resolution).
int nvt_touch_row_center(int row);
int nvt_touch_column_center(int column);
#endif

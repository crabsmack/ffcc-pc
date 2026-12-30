// port/p5/camera_shared.h: the split camera's views, shared by camera.cpp (the game's flags) and
// camera_host.cpp (the port's). Plain data: under town_split it is the sim section "split_cam"
// (saved, restored and digested; no host pointers in it).
#pragma once

#include "camera.h"

enum { kPortCamSeats = 8 };

enum {
    PORT_CAM_PLANT_NONE = 0,
    PORT_CAM_PLANT_LEAK = 1,
    PORT_CAM_PLANT_NO_EVENTS = 2,
    PORT_CAM_PLANT_NO_UNION = 3,
    PORT_CAM_PLANT_HOST_TIME = 4,
    PORT_CAM_PLANT_S_2D = 5,      // the CPU-projected 2D left at S's place
    PORT_CAM_PLANT_S_ANCHOR = 6,  // camera-anchored particle sets drawn with L's projection (in front of S)
    PORT_CAM_PLANT_RESERVED_7 = 7,   // (unused: the camera fade from L is off by default, FFCC_CAM_FADE)
    PORT_CAM_PLANT_NO_BOUND = 8,  // the scenery bound measures but never pulls the picture back
    PORT_CAM_PLANT_S_VIEW = 9,    // A10's comparison: the picture is S's while the bound's peeks measure it
};

struct PortCamViews {
    int pass;                        // the scenegraph passes seen (a count; 0 before the first)
    int active;                      // this pass's views are split
    int leashOff;                    // town_split: the leash is off this pass
    int seats;                       // the runtime player count the views were computed for
    int present;                     // a bit per seat with a player object
    float delta[kPortCamSeats][3];   // world space: the seat's player - the mean of the present players
    float viewOff[kPortCamSeats][3]; // view space: R(S) * delta
    float cullBack;                  // the draw-only culls' apex pull-back (0 when not split)
};

// A10, the scenery bound (presentation, host-side; camera_host.cpp): EFB depth peeks at the local player's
// body and on a grid over the picture, captured where the HUD starts drawing (the 3D picture complete)
enum { kPortCamBodyPts = 3, kPortCamGridX = 8, kPortCamGridY = 6 };
struct PortCamProbe {
    int n;                       // points: the body's first (kPortCamBodyPts), then the grid
    unsigned short x[kPortCamBodyPts + kPortCamGridX * kPortCamGridY], y[kPortCamBodyPts + kPortCamGridX * kPortCamGridY];
    float bodyDepth[kPortCamBodyPts];   // the body points' view depth from the picture's camera (L)
    int bodyOn[kPortCamBodyPts];        // the body point is on the picture
    float playerDepth;           // the local player's view depth from L (the grid's cover threshold scales with it)
    float p22, p23;              // the projection's depth row: EFB z (0..1) = 1 - p22 - p23 / z_view
};

#ifdef __cplusplus
extern "C" {
#endif
// camera_host.cpp: once a pass (its start), the latest peeks judged and the picture's scale updated; the
// local seat's world delta (0 0 0 and split 0 when the views are not split)
void port_cam_bound_pass(int split, const float delta[3]);
// the picture's share of the local view offset (1: L, 0: S), constant over a pass
float port_cam_bound_scale(void);
void port_cam_bound_capture(const PortCamProbe* p);
void port_cam_bound_publish(void);   // the bound's counts into the status record
PortCamViews* port_cam_views(void);
int port_cam_cfg_mode(void);
int port_cam_cfg_seat(void);
int port_cam_cfg_plant(void);
float port_cam_host_jitter(void);
int port_cam_fade_l_on(void);   // FFCC_CAM_FADE=l
#ifdef __cplusplus
}
#endif

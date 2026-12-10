/*
===========================================================================
Copyright (C) 2026 the OpenMoHAA team

This file is part of OpenMoHAA source code.

OpenMoHAA source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

OpenMoHAA source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with OpenMoHAA source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

// cg_viewkick.h: the weapon's view kick on the server's clock, its shots
// predicted (Added; cg_viewkick.c, cg_viewkickPrediction, on by default)

#pragma once

#include "cg_local.h"

#ifdef __cplusplus
extern "C" {
#endif

// a viewkick command's arguments (ClientGameCommandManager::EventViewKick)
typedef struct {
    float vkmin[2], vkmax[2]; // pitch, yaw
    float recenter;
    int   pattern; // 1 "T", 2 "V", 0 neither
    float pitchMax, yawMax, scatterPitchMax;
    float minDecay, maxDecay;
} vkParams_t;

void CG_ViewKick_RegisterCvars(void);
// a new connection or map: forget everything, the weapons too
void CG_ViewKick_Init(void);
// once a frame, after CG_ProcessSnapshots: reads the usercmds and snapshots that came since
void CG_ViewKick_BeginFrame(void);
// the kick to add to the view this frame (degrees, pitch and yaw)
void CG_ViewKick_Angles(float out[2]);
// to add to the view's angles for the eye angles of a packet written now: the
// server holds a packet's eye angles until the next packet (up to
// cl_maxpackets' time), so they carry the kick at the next shot's frame (with
// none predicted, at the frame that runs the packet), where the view shows it
// at the packet's arrival
void CG_ViewKick_EyeAdjust(float out[2]);
// a viewkick command of our weapon: qtrue when its shot's kick is kept here
// (stock's mustn't add it again), qfalse for stock's
qboolean CG_ViewKick_Event(const vkParams_t *p);

#ifdef __cplusplus
}
#endif

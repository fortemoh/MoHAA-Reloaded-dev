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

// cg_viewkick.c: the weapon's view kick on the server's clock (Added)
//
// The server aims a shot along the eye angles of the last packet it read
// before the frame that fires it. Stock adds a shot's kick to the view when
// the snapshot with the shot is drawn, so the eye angles carrying it reach the
// server a round trip and more after the shot: with ping the kick has decayed
// less by the next shot, and from about 90 ms it misses the next shot.
//
// Here a kick starts VK_DELAY_MSEC after the server frame of its shot, as
// stock's does in a local game, and decays from there as stock's does
// (CG_CalcViewValues), and the view, so the eye angles sent too, shows it as
// it will be when the server reads the next packet. Snapshots
// acking our usercmds tell when that is. The shots that packets already sent
// will fire are predicted: held fire shoots on a fixed grid after its first
// shot, the first comes a learned time after the frame that ran the press,
// and none without rounds in the clip or while the gun is busy. A kick is only
// in packets that reach the server after the latest frame its shot can be in,
// so it never moves its own shot; where in that range it starts is guessed
// from where our usercmds a whole number of frames before it ran. A snapshot
// that shows a shot confirms it; one that passes a predicted shot's frame
// without it drops it. Such a change shows at once while fire is held (the
// next shot may be near) and fades out otherwise (VK_FADE_MSEC). A shot's
// random draws are made once, on the client, as stock's. A weapon is predicted
// once it fired twice in one hold (an automatic one): until then, for the rest
// of that hold and for the others, stock's kick stays.

#include "cg_local.h"
#include "cg_viewkick.h"

static cvar_t *cg_viewkickPrediction;
static cvar_t *vk_maxpackets; // cl_maxpackets

#define VK_WEAPONS     1024  // item indexes (playerState_t::activeItems[ITEM_WEAPON])
#define VK_LAGS        8     // first shots kept per weapon
#define VK_SHOTS       32    // confirmed shots not yet in the base
#define VK_PREDICT     16    // predicted shots at most
#define VK_HOLDS       16    // fire presses kept
#define VK_SAMPLES     40    // snapshots of packet timing kept (2 s at 20 a second)
#define VK_RUNS        64    // snapshots kept of which usercmds they ran
#define VK_MIN_SAMPLES 10
#define VK_DRAWS       128
#define VK_PENDING     16
#define VK_MARGIN      5     // ms: a packet sooner or later than any seen yet
#define VK_FOLD_MSEC   300   // confirmed shots this much older than the newest snapshot go into the base
#define VK_FADE_MSEC   30.0f // a correction fades out: a third left after that many ms
// a kick starts this long after its shot's frame (ms): as stock's in a local
// game, where the shot's snapshot is drawn and the next packet goes that much
// later (measured: 12.0 over 412 bursts, Thompson and StG, 125 packets a second)
#define VK_DELAY_MSEC  12.0f
#define VK_PHANTOMS    3     // predicted shots in a row that never came: the fire interval is learned again

typedef struct {
    vkParams_t params;
    int        haveParams;
    int        interval;     // ms from shot to shot in held fire, 0 not seen yet
    int        lag[VK_LAGS]; // ms from the frame that ran a press to its first shot
    int        lagCount, lagHead;
    int        phantoms;
} vkWeapon_t;

typedef struct {
    int time; // the server frame it fired in; predicted, the likeliest
    int late; // predicted, the latest it can be
    int seq;  // its draws
    int weapon;
} vkShot_t;

typedef struct {
    int id;
    int press;    // serverTime of the usercmd that pressed fire
    int release;  // of the one that let go, 0 while held
    int pressRun; // the server frame that ran the press: 0 not yet, -1 not known
    int ready;    // the gun was ready then, rounds in the clip
    int shots;    // confirmed shots in it
    int stock;    // its shots' kicks are stock's
} vkHold_t;

// the usercmds stamped after from up to to ran in frame
typedef struct {
    int from, to, frame;
} vkRun_t;

// the kick and how it decays: the last shot's (as stock's cg.viewkick*)
typedef struct {
    float kick[2];
    float recenter, minDecay, maxDecay;
} vkKick_t;

static vkWeapon_t s_weapons[VK_WEAPONS];
static float      s_draws[VK_DRAWS][4];
static int        s_drawn; // draws made for every seq below this
static snapshot_t s_snap;  // the snapshot being read (too big for the stack)

static struct {
    int active;
    int frameMsec;

    // usercmds read
    int      lastCmdNum, held, nextHoldId;
    vkHold_t holds[VK_HOLDS];
    int      holdCount;

    // when our packets reach the server, for each snapshot: its frame less the
    // stamp of the last packet it ran (that came before it), and the frame
    // before less the stamp of the first one (that came after that)
    int     hi[VK_SAMPLES], lo[VK_SAMPLES], hiCount, hiHead;
    vkRun_t runs[VK_RUNS];
    int     runCount, runHead;

    // the newest snapshot read
    int lastSnapNum;
    int haveSnap; // ours and alive
    int snapTime, snapCmdTime;
    int weapon, clip, rounds, vmChanged, ready;

    // the kicks: the base holds those of all shots before the list
    vkKick_t base;
    float    baseTime; // when its last kick started
    vkShot_t shots[VK_SHOTS];
    int      shotCount;
    int      seq; // the next confirmed shot's draws
    int      haveLastShot, lastShot, lastShotWeapon, lastShotHold;
    int      pending[VK_PENDING], pendingCount; // kept shots whose viewkick command hasn't come yet

    // what the view showed
    vkShot_t shown[VK_PREDICT];
    int      shownCount;
    int      shownEnd; // the seq after its last predicted shot
    int      fresh;    // a shot was confirmed that it didn't show
    float    offset[2];
    float    out[2];
    int      timing; // the frame's VK_Timing
    float    aMin, aMax, aMid;
} vk;

void CG_ViewKick_RegisterCvars(void)
{
    // Added: 1 the view kick on the server's clock, held fire's shots
    // predicted (cg_viewkick.c); 0 stock's; 2 also prints each correction
    cg_viewkickPrediction = cgi.Cvar_Get("cg_viewkickPrediction", "1", CVAR_ARCHIVE);
    vk_maxpackets         = cgi.Cvar_Get("cl_maxpackets", "125", 0);
}

// forget the shots and their kick, keep what was learned
static void VK_ResetShots(void)
{
    memset(&vk.base, 0, sizeof(vk.base));
    vk.baseTime     = 0;
    vk.shotCount    = 0;
    vk.seq          = s_drawn;
    vk.haveLastShot = 0;
    vk.pendingCount = 0;
    vk.shownCount   = 0;
    vk.shownEnd     = vk.seq;
    vk.fresh        = 0;
    vk.offset[0] = vk.offset[1] = 0;
    vk.out[0] = vk.out[1] = 0;
}

void CG_ViewKick_Init(void)
{
    const int fps = atoi(Info_ValueForKey(CG_ConfigString(CS_SERVERINFO), "sv_fps"));

    memset(&vk, 0, sizeof(vk));
    memset(s_weapons, 0, sizeof(s_weapons));
    vk.frameMsec  = fps > 0 ? 1000 / fps : 50;
    vk.lastCmdNum = cgi.GetCurrentCmdNumber();
    VK_ResetShots();
}

/*
==================
The kick
==================
*/

// a shot's random draws, made once
static const float *VK_Draws(int seq)
{
    while (s_drawn <= seq) {
        float *d = s_draws[s_drawn % VK_DRAWS];

        d[0] = random();
        d[1] = random();
        d[2] = crandom();
        d[3] = crandom();
        s_drawn++;
    }
    return s_draws[seq % VK_DRAWS];
}

// stock's decay of one axis over msec: |kick| * recenter degrees a second, at
// least minDecay and at most maxDecay
static float VK_DecayAxis(float k, const vkKick_t *d, float msec)
{
    float a = fabsf(k), t = msec * 0.001f;

    if (a <= 0 || t <= 0) {
        return k;
    }
    if (d->maxDecay > d->minDecay && d->recenter > 0) {
        float edge = d->maxDecay / d->recenter;

        if (a > edge) {
            const float need = (a - edge) / d->maxDecay;

            if (t <= need) {
                a -= d->maxDecay * t;
                return k > 0 ? a : -a;
            }
            a = edge;
            t -= need;
        }
        edge = d->minDecay / d->recenter;
        if (a > edge) {
            const float need = logf(a / edge) / d->recenter;

            if (t <= need) {
                a *= expf(-d->recenter * t);
                return k > 0 ? a : -a;
            }
            a = edge;
            t -= need;
        }
    }
    a -= d->minDecay * t;
    if (a <= 0) {
        return 0;
    }
    return k > 0 ? a : -a;
}

static void VK_Decay(vkKick_t *k, float msec)
{
    if (msec > 0) {
        k->kick[0] = VK_DecayAxis(k->kick[0], k, msec);
        k->kick[1] = VK_DecayAxis(k->kick[1], k, msec);
    }
}

// a shot's kick, as EventViewKick adds it
static void VK_Apply(vkKick_t *k, const vkShot_t *shot)
{
    const vkWeapon_t *w = &s_weapons[shot->weapon];
    const vkParams_t *p = &w->params;
    const float      *r;

    if (!w->haveParams) {
        return;
    }
    r = VK_Draws(shot->seq);

    k->kick[0] += p->vkmin[0] + r[0] * (p->vkmax[0] - p->vkmin[0]);
    if (p->pattern == 1) {
        k->kick[1] += p->vkmin[1] + r[1] * (p->vkmax[1] - p->vkmin[1]);
    } else if (p->pattern == 2) {
        k->kick[1] += k->kick[0] * (p->vkmin[1] + r[1] * (p->vkmax[1] - p->vkmin[1]));
    }

    if (k->kick[0] < p->scatterPitchMax) {
        if (k->kick[0] <= -p->scatterPitchMax) {
            k->kick[0] += r[2] * 0.25f;
            k->kick[1] += r[3] * 0.25f;
        }
    } else {
        k->kick[0] -= r[2] * 0.25f;
        k->kick[1] += r[3] * 3.5f;
    }

    k->kick[0] = Com_Clamp(-p->pitchMax, p->pitchMax, k->kick[0]);
    k->kick[1] = Com_Clamp(-p->yawMax, p->yawMax, k->kick[1]);

    k->recenter = p->recenter;
    k->minDecay = p->minDecay;
    k->maxDecay = p->maxDecay;
}

// the kick at server time t: the base, then the confirmed shots and the
// predicted ones up to t
static void VK_KickAt(float t, const vkShot_t *pred, int numPred, float out[2])
{
    vkKick_t k   = vk.base;
    float    now = vk.baseTime;

    for (int i = 0; i < vk.shotCount + numPred; i++) {
        const vkShot_t *s     = i < vk.shotCount ? &vk.shots[i] : &pred[i - vk.shotCount];
        const float     start = s->time + VK_DELAY_MSEC;

        if (start > t) {
            break;
        }
        VK_Decay(&k, start - now);
        now = start;
        VK_Apply(&k, s);
    }
    VK_Decay(&k, t - now);
    out[0] = k.kick[0];
    out[1] = k.kick[1];
}

// the oldest confirmed shot into the base
static void VK_Fold(void)
{
    const float start = vk.shots[0].time + VK_DELAY_MSEC;

    VK_Decay(&vk.base, start - vk.baseTime);
    VK_Apply(&vk.base, &vk.shots[0]);
    vk.baseTime = start;
    vk.shotCount--;
    memmove(vk.shots, vk.shots + 1, sizeof(vkShot_t) * vk.shotCount);
}

/*
==================
Timing
==================
*/

// how far apart our usercmds are stamped (ms): cl_movefps' step, or a frame's
static int VK_CmdMsec(void)
{
    return cl_movefps->integer > 0 ? 1000 / (int)Com_Clamp(85, 125, cl_movefps->integer) : Q_max(cg.frametime, 1);
}

// how far apart our packets go (ms): a usercmd's step, or cl_maxpackets' in whole steps
static int VK_PacketMsec(void)
{
    const int cmd = VK_CmdMsec();
    const int pkt = vk_maxpackets->integer > 0 ? 1000 / vk_maxpackets->integer : 0;

    return Q_max(cmd, (pkt + cmd - 1) / cmd * cmd);
}

// how long from a packet's stamp (its last usercmd's) it reaches the server
// (ms): aMin the soonest it can, aMax the latest, aMid the likeliest. Each hi
// is at least its packet's time, each lo less than its packet's, so all seen
// were above the smallest lo and at most the largest hi. With the time
// steady it is between the largest lo and the smallest hi: the likeliest is
// the middle of those
static int VK_Timing(float *aMin, float *aMax, float *aMid)
{
    int minHi, maxHi, minLo, maxLo;

    if (vk.hiCount < VK_MIN_SAMPLES) {
        return 0;
    }
    minHi = maxHi = vk.hi[0];
    minLo = maxLo = vk.lo[0];
    for (int i = 1; i < vk.hiCount; i++) {
        minHi = Q_min(minHi, vk.hi[i]);
        maxHi = Q_max(maxHi, vk.hi[i]);
        minLo = Q_min(minLo, vk.lo[i]);
        maxLo = Q_max(maxLo, vk.lo[i]);
    }
    *aMin = minLo - VK_MARGIN;
    *aMax = maxHi + VK_MARGIN;
    *aMid = Com_Clamp(*aMin, *aMax, 0.5f * (minHi + maxLo));
    return 1;
}

// the first server frame at or after server time x
static int VK_FrameAt(float x)
{
    const int fm = vk.frameMsec;

    return vk.snapTime + (int)ceilf((x - vk.snapTime) / fm) * fm;
}

// the frame that ran the usercmd stamped t, 0 not known
static int VK_RunFrame(int t)
{
    for (int i = 0; i < vk.runCount; i++) {
        const vkRun_t *r = &vk.runs[i];

        if (r->from < t && t <= r->to) {
            return r->frame;
        }
    }
    return 0;
}

// the likeliest frame to run a usercmd stamped t: our packets keep their place
// in the server's frame, so as the usercmds a whole number of frames before it
// ran (the middle of the three newest known); else, or when a packet carries
// more than one usercmd (the earlier ones went later than their stamp), from aMid
static int VK_GuessFrame(int t, float aMid)
{
    int f[3], n = 0;

    if (VK_PacketMsec() > VK_CmdMsec()) {
        return VK_FrameAt(t + aMid);
    }
    for (int k = 1; k <= 20 && n < 3; k++) {
        const int run = VK_RunFrame(t - k * vk.frameMsec);

        if (run) {
            f[n++] = run + k * vk.frameMsec;
        }
    }
    if (!n) {
        return VK_FrameAt(t + aMid);
    }
    if (n == 3) {
        const int lo = Q_min(f[0], Q_min(f[1], f[2])), hi = Q_max(f[0], Q_max(f[1], f[2]));

        return f[0] + f[1] + f[2] - lo - hi;
    }
    return f[0];
}

/*
==================
Usercmds
==================
*/

static vkHold_t *VK_Hold(int id)
{
    for (int i = 0; i < vk.holdCount; i++) {
        if (vk.holds[i].id == id) {
            return &vk.holds[i];
        }
    }
    return NULL;
}

// the newest hold pressed by the usercmd at serverTime t, 0 none
static int VK_HoldAt(int t)
{
    for (int i = vk.holdCount - 1; i >= 0; i--) {
        if (vk.holds[i].press <= t) {
            return vk.holds[i].id;
        }
    }
    return 0;
}

// the usercmds made since: when fire (primary, alone) was pressed and let go
static void VK_ReadCommands(void)
{
    const int cur = cgi.GetCurrentCmdNumber();
    usercmd_t cmd;

    if (cur < vk.lastCmdNum || cur - vk.lastCmdNum >= CMD_BACKUP) {
        vk.lastCmdNum = cur - 1;
    }
    for (int n = vk.lastCmdNum + 1; n <= cur; n++) {
        int held;

        if (!cgi.GetUserCmd(n, &cmd)) {
            continue;
        }
        held = (cmd.buttons & BUTTON_ATTACKLEFT) && !(cmd.buttons & BUTTON_ATTACKRIGHT);
        if (held && !vk.held) {
            vkHold_t *h;

            if (vk.holdCount == VK_HOLDS) {
                vk.holdCount--;
                memmove(vk.holds, vk.holds + 1, sizeof(vkHold_t) * vk.holdCount);
            }
            h = &vk.holds[vk.holdCount++];
            memset(h, 0, sizeof(*h));
            h->id    = ++vk.nextHoldId;
            h->press = cmd.serverTime;
        } else if (!held && vk.held && vk.holdCount) {
            vk.holds[vk.holdCount - 1].release = cmd.serverTime;
        }
        vk.held = held;
    }
    vk.lastCmdNum = cur;
}

/*
==================
Prediction
==================
*/

// the learned lags' least, most and the newest
static int VK_LagRange(const vkWeapon_t *w, int *lo, int *hi, int *last)
{
    if (!w->lagCount) {
        return 0;
    }
    *lo = *hi = w->lag[0];
    for (int i = 1; i < w->lagCount; i++) {
        *lo = Q_min(*lo, w->lag[i]);
        *hi = Q_max(*hi, w->lag[i]);
    }
    *last = w->lag[(w->lagHead + VK_LAGS - 1) % VK_LAGS];
    return 1;
}

// the shots after the newest snapshot that packets already sent will fire,
// oldest first, as far as those a packet sent now reaches the server after
// (late < safe): only what is certain, each at its likeliest frame and the
// latest it can be in
static int VK_Predict(vkShot_t *out, float aMin, float aMax, float aMid, float safe)
{
    const vkWeapon_t *w;
    int               n = 0, rounds, haveLag, lagLo = 0, lagHi = 0, lagLast = 0, haveLast;
    int               last = 0, lastLikely = 0, lastLate = 0;

    if (!vk.haveSnap || !vk.ready || vk.weapon < 0 || vk.weapon >= VK_WEAPONS) {
        return 0;
    }
    w = &s_weapons[vk.weapon];
    if (!w->haveParams || !w->interval) {
        return 0;
    }
    // a kick of stock's is still decaying: stock's until it is gone
    if (cg.viewkick[0] || cg.viewkick[1]) {
        return 0;
    }
    rounds   = vk.rounds;
    haveLag  = VK_LagRange(w, &lagLo, &lagHi, &lagLast);
    haveLast = vk.haveLastShot && vk.lastShotWeapon == vk.weapon;
    if (haveLast) {
        last = lastLikely = lastLate = vk.lastShot;
    }

    for (int i = 0; i < vk.holdCount && n < VK_PREDICT && rounds > 0; i++) {
        const vkHold_t *h = &vk.holds[i];
        int             next, nextLikely, nextLate;

        // let go before the newest snapshot's frame: its shots are all known
        if (h->release && h->release + aMax <= vk.snapTime) {
            continue;
        }
        // its kicks are stock's
        if (h->stock) {
            return n;
        }

        if (haveLast && vk.lastShotHold == h->id) {
            // held fire goes on, a shot each interval
            next       = last + w->interval;
            nextLikely = lastLikely + w->interval;
            nextLate   = lastLate + w->interval;
        } else {
            int pe, pk, pl;

            // the first: the frame that runs the press and the learned time after it
            if (!haveLag || h->pressRun < 0) {
                return n;
            }
            if (h->pressRun > 0) {
                pe = pk = pl = h->pressRun;
            } else {
                pe = VK_FrameAt(h->press + aMin);
                pl = VK_FrameAt(h->press + aMax);
                pk = Com_Clamp(pe, pl, VK_GuessFrame(h->press, aMid));
            }
            pe += lagLo;
            pk += Com_Clamp(lagLo, lagHi, lagLast);
            pl += lagHi;
            // and not before the gun is ready again
            if (haveLast) {
                pe = Q_max(pe, last + w->interval);
                pk = Q_max(pk, lastLikely + w->interval);
                pl = Q_max(pl, lastLate + w->interval);
            }
            next       = pe;
            nextLikely = pk;
            nextLate   = pl;
        }

        while (n < VK_PREDICT && rounds > 0) {
            // the newest snapshot passed its frame without it (the gun was busy,
            // fire wasn't seen held...): the server will tell
            if (nextLate <= vk.snapTime) {
                return n;
            }
            if (next <= vk.snapTime) {
                next = vk.snapTime + vk.frameMsec;
            }
            nextLikely = Com_Clamp(next, nextLate, nextLikely);
            // a packet sent now may reach the server before it
            if (nextLate >= safe) {
                return n;
            }
            // fire held in the last packet the server reads before its frame
            if (h->release && h->release <= nextLate - aMin) {
                if (h->release + aMax <= next) {
                    // let go before it for sure: on to the next press
                    break;
                }
                return n;
            }
            out[n].time   = nextLikely;
            out[n].late   = nextLate;
            out[n].seq    = vk.seq + n;
            out[n].weapon = vk.weapon;
            n++;
            rounds--;
            haveLast   = 1;
            last       = next;
            lastLikely = nextLikely;
            lastLate   = nextLate;
            next += w->interval;
            nextLikely += w->interval;
            nextLate += w->interval;
        }
    }
    return n;
}

// the kick for server time aMid after cg.time, with the shots a packet sent now
// reaches the server after; keep: what the view shows
static void VK_Shown(float aMin, float aMax, float aMid, float out[2], int keep)
{
    vkShot_t  pred[VK_PREDICT];
    const int n = VK_Predict(pred, aMin, aMax, aMid, cg.time + aMin);

    VK_KickAt(cg.time + aMid, pred, n, out);
    if (keep) {
        memcpy(vk.shown, pred, sizeof(vkShot_t) * n);
        vk.shownCount = n;
        vk.shownEnd   = vk.seq + n;
    }
}

/*
==================
Snapshots
==================
*/

static int VK_Ready(const playerState_t *ps)
{
    switch (ps->iViewModelAnim) {
    case VM_ANIM_CHARGE:
    case VM_ANIM_RECHAMBER:
    case VM_ANIM_RELOAD:
    case VM_ANIM_RELOAD_SINGLE:
    case VM_ANIM_RELOAD_END:
    case VM_ANIM_PULLOUT:
    case VM_ANIM_PUTAWAY:
    case VM_ANIM_LADDERSTEP:
        return 0;
    default:
        break;
    }
    return !(ps->pm_flags & (PMF_FROZEN | PMF_INTERMISSION | PMF_TURRET));
}

// a shot the server fired at frame time; inexact: the time is a guess (a
// snapshot or more went unread)
static void VK_Confirm(int time, int weapon, int holdId, int inexact)
{
    vkWeapon_t *w        = &s_weapons[weapon];
    vkHold_t   *h        = VK_Hold(holdId);
    const int   sameHold = vk.haveLastShot && vk.lastShotWeapon == weapon && holdId && vk.lastShotHold == holdId;

    // held fire's interval: the shortest from one shot to the next in a hold
    if (sameHold && !inexact) {
        const int d = time - vk.lastShot;

        if (d >= vk.frameMsec && (!w->interval || d < w->interval)) {
            w->interval = d;
        }
    }
    // a first shot with the gun ready at the press: how long after the frame that ran it
    if (h && !h->shots && h->pressRun > 0 && h->ready && !inexact
        && (!vk.haveLastShot || vk.lastShotWeapon != weapon
            || h->pressRun >= vk.lastShot + (w->interval ? w->interval : 500))) {
        const int lag = time - h->pressRun;

        if (lag >= 0 && lag <= 500) {
            w->lag[w->lagHead] = lag;
            w->lagHead         = (w->lagHead + 1) % VK_LAGS;
            if (w->lagCount < VK_LAGS) {
                w->lagCount++;
            }
        }
    }

    // kept here once the weapon is known to fire held. Stock's kick until then,
    // while a kick of stock's is still decaying and for the rest of a hold that
    // began with stock's: two kicks decaying side by side lose a part
    if (w->haveParams && w->interval && vk.hiCount >= VK_MIN_SAMPLES && !(h && h->stock) && !cg.viewkick[0]
        && !cg.viewkick[1]) {
        vkShot_t *s;

        if (vk.shotCount == VK_SHOTS) {
            VK_Fold();
        }
        s         = &vk.shots[vk.shotCount++];
        s->time   = time;
        s->late   = time;
        s->seq    = vk.seq;
        s->weapon = weapon;

        if (vk.seq >= vk.shownEnd) {
            vk.fresh = 1;
            if (cg_viewkickPrediction->integer > 1) {
                cgi.Printf("viewkick: shot at %d not predicted\n", time);
            }
        } else {
            w->phantoms = 0;
            for (int i = 0; i < vk.shownCount; i++) {
                const vkShot_t *p = &vk.shown[i];

                if (p->seq == vk.seq && (p->time != time || p->late != time) && cg_viewkickPrediction->integer > 1) {
                    cgi.Printf(
                        "viewkick: shot at %d predicted at %+d..%+d ms\n", time, p->time - time, p->late - time
                    );
                }
            }
        }
        vk.seq++;

        if (vk.pendingCount == VK_PENDING) {
            vk.pendingCount--;
            memmove(vk.pending, vk.pending + 1, sizeof(int) * vk.pendingCount);
        }
        vk.pending[vk.pendingCount++] = time;
    } else if (h) {
        h->stock = 1;
    }

    vk.haveLastShot   = 1;
    vk.lastShot       = time;
    vk.lastShotWeapon = weapon;
    vk.lastShotHold   = holdId;
    if (h) {
        h->shots++;
    }
}

static void VK_ReadSnapshot(const snapshot_t *snap)
{
    const playerState_t *ps  = &snap->ps;
    const int            gap = !vk.haveSnap || snap->serverTime - vk.snapTime != vk.frameMsec;
    int                  weapon, clip, holdId, n = 0;

    if (ps->clientNum != cg.clientNum || (ps->pm_flags & PMF_SPECTATING) || ps->stats[STAT_HEALTH] <= 0) {
        vk.haveSnap = 0;
        vk.snapTime = snap->serverTime;
        return;
    }

    // when our packets reach the server, and which usercmds this frame ran. The
    // first packet after the frame before goes a packet's time after the last
    // one it ran, or sooner (a shot's sub-grid usercmd goes at once)
    if (!gap && ps->commandTime > vk.snapCmdTime) {
        vkRun_t  *r     = &vk.runs[vk.runHead];
        const int first = Q_min(vk.snapCmdTime + VK_PacketMsec(), ps->commandTime);

        vk.hi[vk.hiHead] = snap->serverTime - ps->commandTime;
        vk.lo[vk.hiHead] = vk.snapTime - first;
        vk.hiHead        = (vk.hiHead + 1) % VK_SAMPLES;
        if (vk.hiCount < VK_SAMPLES) {
            vk.hiCount++;
        }
        r->from    = vk.snapCmdTime;
        r->to      = ps->commandTime;
        r->frame   = snap->serverTime;
        vk.runHead = (vk.runHead + 1) % VK_RUNS;
        if (vk.runCount < VK_RUNS) {
            vk.runCount++;
        }
    }

    // the frames that ran our presses
    for (int i = 0; i < vk.holdCount; i++) {
        vkHold_t *h = &vk.holds[i];

        if (!h->pressRun && h->press <= ps->commandTime) {
            h->pressRun = !gap && h->press > vk.snapCmdTime ? snap->serverTime : -1;
            h->ready    = VK_Ready(ps) && ps->stats[STAT_CLIPAMMO] > 0;
        }
    }

    // the shots it fired: rounds gone from the clip, or the fire animation
    // started again (a gun that doesn't use them)
    weapon = ps->activeItems[ITEM_WEAPON];
    clip   = ps->stats[STAT_CLIPAMMO];
    if (vk.haveSnap && weapon == vk.weapon && weapon >= 0 && weapon < VK_WEAPONS) {
        if (clip < vk.clip) {
            n = vk.clip - clip;
        } else if (ps->iViewModelAnimChanged != vk.vmChanged && ps->iViewModelAnim == VM_ANIM_FIRE) {
            n = 1;
        }
        n = Q_min(n, 8);
    }
    holdId = VK_HoldAt(ps->commandTime);
    for (int i = 0; i < n; i++) {
        const int iv = s_weapons[weapon].interval ? s_weapons[weapon].interval : vk.frameMsec;

        VK_Confirm(snap->serverTime - (n - 1 - i) * iv, weapon, holdId, gap || n > 1);
    }

    vk.haveSnap    = 1;
    vk.snapTime    = snap->serverTime;
    vk.snapCmdTime = ps->commandTime;
    vk.weapon      = weapon;
    vk.clip        = clip;
    vk.rounds      = ps->stats[STAT_MAXCLIPAMMO] > 0 ? clip : 0;
    vk.vmChanged   = ps->iViewModelAnimChanged;
    vk.ready       = VK_Ready(ps);
}

// predicted shots the view showed that the newest snapshot passed without
static void VK_Phantoms(void)
{
    for (int i = 0; i < vk.shownCount; i++) {
        const vkShot_t *s = &vk.shown[i];
        vkWeapon_t     *w = &s_weapons[s->weapon];

        if (s->seq < vk.seq || s->late > vk.snapTime) {
            continue;
        }
        if (cg_viewkickPrediction->integer > 1) {
            cgi.Printf("viewkick: predicted shot at %d..%d never came\n", s->time, s->late);
        }
        if (++w->phantoms >= VK_PHANTOMS) {
            // it doesn't fire held as learned: learn it again
            w->interval = 0;
            w->phantoms = 0;
            if (cg_viewkickPrediction->integer > 1) {
                cgi.Printf("viewkick: weapon %d's fire interval forgotten\n", s->weapon);
            }
        }
    }
}

/*
==================
The frame
==================
*/

void CG_ViewKick_BeginFrame(void)
{
    const int active = cg_viewkickPrediction->integer && cgs.gametype != GT_SINGLE_PLAYER && !cg.demoPlayback
                    && cg.snap->ps.clientNum == cg.clientNum && !(cg.snap->ps.pm_flags & PMF_SPECTATING)
                    && cg.snap->ps.stats[STAT_HEALTH] > 0;
    float aMin, aMax, aMid;
    int   latest, latestTime, timing;

    cgi.GetCurrentSnapshotNumber(&latest, &latestTime);
    if (latest < vk.lastSnapNum) {
        // a new connection numbers snapshots from the start again
        vk.lastSnapNum = latest - 1;
    }

    if (!active) {
        // stock's kick; when on again, from the newest snapshot and usercmd
        if (vk.active) {
            VK_ResetShots();
        }
        vk.active      = 0;
        vk.lastSnapNum = latest;
        vk.lastCmdNum  = cgi.GetCurrentCmdNumber();
        vk.held        = 0;
        vk.holdCount   = 0;
        vk.haveSnap    = 0;
        return;
    }
    vk.active = 1;

    VK_ReadCommands();

    if (cg.frametime > 0) {
        const float f = expf(-cg.frametime / VK_FADE_MSEC);

        vk.offset[0] *= f;
        vk.offset[1] *= f;
    }

    timing = VK_Timing(&aMin, &aMax, &aMid);
    if (latest > vk.lastSnapNum) {
        float before[2], after[2];

        if (timing) {
            VK_Shown(aMin, aMax, aMid, before, 0);
        }
        vk.fresh = 0;
        for (int n = Q_max(vk.lastSnapNum + 1, latest - 31); n <= latest; n++) {
            if (!cgi.GetSnapshot(n, &s_snap) || s_snap.serverTime <= vk.snapTime
                || (s_snap.snapFlags & SNAPFLAG_NOT_ACTIVE)) {
                continue;
            }
            VK_ReadSnapshot(&s_snap);
        }
        vk.lastSnapNum = latest;

        while (vk.shotCount && vk.shots[0].time < vk.snapTime - VK_FOLD_MSEC) {
            VK_Fold();
        }
        VK_Phantoms();

        // a change to what the view showed fades out, unless fire is held: the
        // next shot may be near. A shot it didn't show comes at once
        if (timing && !vk.fresh && !vk.held) {
            VK_Shown(aMin, aMax, aMid, after, 0);
            vk.offset[0] += before[0] - after[0];
            vk.offset[1] += before[1] - after[1];
        }
        timing = VK_Timing(&aMin, &aMax, &aMid);
    }

    vk.timing = timing;
    vk.aMin   = aMin;
    vk.aMax   = aMax;
    vk.aMid   = aMid;
    if (timing) {
        VK_Shown(aMin, aMax, aMid, vk.out, 1);
    } else {
        vk.out[0] = vk.out[1] = 0;
        vk.shownCount = 0;
        vk.shownEnd   = vk.seq;
    }
    vk.out[0] += vk.offset[0];
    vk.out[1] += vk.offset[1];
}

void CG_ViewKick_Angles(float out[2])
{
    out[0] = vk.active ? vk.out[0] : 0;
    out[1] = vk.active ? vk.out[1] : 0;
}

void CG_ViewKick_EyeAdjust(float out[2])
{
    vkShot_t  pred[VK_PREDICT];
    usercmd_t cmd;
    float     kick[2];
    int       first, at, n, before;

    out[0] = out[1] = 0;
    if (!vk.active || !vk.timing || !cgi.GetUserCmd(cgi.GetCurrentCmdNumber(), &cmd)) {
        return;
    }
    // the first frame that can run the packet: the shots surely before it are in
    first = VK_FrameAt(cmd.serverTime + vk.aMin);
    n     = VK_Predict(pred, vk.aMin, vk.aMax, vk.aMid, first + 4 * vk.frameMsec);
    for (before = 0; before < n && pred[before].late < first; before++) {
    }
    // its eye angles count for the next shot only (the packets after carry them
    // for the ones after it): the kick at that shot's frame, else at the likeliest
    // frame to run the packet
    if (before < n) {
        at = Q_max(first, pred[before].time);
    } else {
        at = Com_Clamp(first, VK_FrameAt(cmd.serverTime + vk.aMax), VK_GuessFrame(cmd.serverTime, vk.aMid));
    }
    VK_KickAt(at, pred, before, kick);
    out[0] = kick[0] + vk.offset[0] - vk.out[0];
    out[1] = kick[1] + vk.offset[1] - vk.out[1];
}

qboolean CG_ViewKick_Event(const vkParams_t *p)
{
    const int weapon = cg.snap->ps.activeItems[ITEM_WEAPON];

    if (weapon >= 0 && weapon < VK_WEAPONS) {
        s_weapons[weapon].params     = *p;
        s_weapons[weapon].haveParams = 1;
    }
    if (!vk.active) {
        return qfalse;
    }

    // a kept shot's command, come as its animation is drawn
    while (vk.pendingCount && vk.pending[0] < cg.time - 1000) {
        vk.pendingCount--;
        memmove(vk.pending, vk.pending + 1, sizeof(int) * vk.pendingCount);
    }
    if (!vk.pendingCount) {
        return qfalse;
    }
    vk.pendingCount--;
    memmove(vk.pending, vk.pending + 1, sizeof(int) * vk.pendingCount);
    return qtrue;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * TSU time synchronisation tool
 *
 * Copyright (C) 2018-2022 CESNET
 * Author(s):
 *   Martin Spinler <spinler@cesnet.cz>
 */

#include <err.h>
#include <syslog.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <math.h>

#include <netcope/nccommon.h>
#include <libfdt.h>
#include <nfb/nfb.h>
#include <netcope/tsu.h>

volatile int RUN = 1;

struct nfb_device *dev = NULL;
struct nc_tsu *tsu_comp = NULL;

int arg_debug = 0;
int arg_clk_source = -1;
long double arg_pps_offset = 0;  /* PPS input delay [s] */

/* synchronisation modes, see usage() */
enum sync_mode {
	MODE_SYSTEM,
	MODE_AUTO,
	MODE_PPS,
	MODE_PPS_FREE,
	MODE_COUNT
};

static const char *mode_names[MODE_COUNT] = {"system", "auto", "pps", "pps-free"};

enum sync_mode arg_mode = MODE_AUTO;

int logfile;

#define SLEEPTIME 1000000
#define CONVERGEIN 10.0
#define MAX_DIVERGENCE 600 // maximun divegence in sec - will reset card time if reached
#define SYSTEM_TIME_TIMEOUT 10000
#define GET_SYSTEM_TIME_REPEAT 5
#define GET_SYSTEM_TIME_SPINUP 40000
#define INC_MAX 2.980215192E-08

/* PPS engine settings */
#define PPS_POLL_MARGIN     0.02    /* the PPS register is read this time after the expected PPS edge [s] */
#define PPS_POLL_RETRY      0.1     /* PPS register reading period when the expected PPS is late [s] */
#define PPS_POLL_IDLE       1.0     /* PPS register reading period without PPS [s] */
#define PPS_LOST_TIMEOUT    3.0     /* fall back to holdover or system time without PPS for this time [s] */
#define PPS_CONVERGEIN      10.0    /* time constant of the PPS phase error correction [s] */
#define PPS_STEP_THRESHOLD  10e-6   /* larger phase errors are corrected by stepping the TSU time [s] */
#define PPS_INTERVAL_TOL    1e-3    /* max. relative deviation of a PPS capture interval from whole seconds */
#define PPS_FREQ_WEIGHT     0.1     /* weight of a new measurement in the TSU frequency averaging */
#define PPS_LABEL_MARGIN    0.4     /* fix TSU seconds only if PPS is this close to a system time second [s] */
#define PPS_AUTO_MAX_OFFSET 10e-3   /* auto mode: use PPS only if it is this close to a system time second [s] */
/*
 * Delay of the PPS register capture after the PPS edge [TSU clock cycles]:
 * the capture happens 3 cycles after the PPS edge is first sampled
 * (synchronizer and filter in TSU_PPS_PROCESSING) and the edge precedes
 * the first sampling clock edge by 0.5 cycle on average.
 */
#define PPS_CAPTURE_DELAY   2.5

#define PROGNAME "nfb-tsu"

/*
 * let we define new time unit: 1 xanosecond (1 xs) = 2^-30 s
 * XANOSEC - unit of time: 2^-30[s] ~ 9.313226*10^-9,
 */
#define XANOSEC         1073741824L
#define FRAC            (4294967296.)             /* 2^32 as a double */

struct timespecx {
	int32_t tv_sec;         /* # of seconds since 1.1.1970 (when used as unsigned) */
	int32_t tv_xsec;        /* # of xanoseconds */
};

struct tclock {
	struct timespecx lastSystemTime;
	struct timespecx lastRealTime;

	struct timespecx currentSystemTime;
	struct timespecx currentRealTime;

	uint64_t incr;

	/* INCR change tracking, needed for PPS based frequency measurement */
	unsigned incrChanges;               /* number of INCR changes */
	uint64_t incrPrev;                  /* INCR value before the last change */
	struct nc_tsu_time incrChangeTime;  /* TSU time just after the last change */

	int32_t tsu_gen_frequency;
};

struct tclock ptm_clock;

static inline double xs2us(int32_t x)
{
	return (double) x * 1.0e6 / XANOSEC;
}

uint64_t double2frac64(double val)
{
	uint64_t ret;

	ret = val * FRAC;
	val *= FRAC;
	val -= (double) (ret);
	ret <<= 32;
	ret |= (uint32_t)(val * FRAC);
	return ret;
}

static inline long double frac64b2nsd(uint64_t fr)
{
	const long double c = FRAC * FRAC;
	return fr / c * 1e9;
}

void print_tsx(const char* prefix, struct timespecx tsx, const char * suffix)
{
	char str[80];
	struct tm *time;
	time_t timer;

	if (prefix)
		printf("%s", prefix);

	timer = (time_t) (uint32_t) tsx.tv_sec;
	time = localtime(&timer);
	strftime(str, sizeof(str), "%F %T", time);
	printf("%s", str);
	printf(".%09d", (uint32_t) (xs2us(tsx.tv_xsec)*1000));

	if (suffix)
		printf("%s", suffix);
}

void sys_get_time(struct timespecx *tsx)
{
	struct timespec ts;
	long double tmp;

	clock_gettime(CLOCK_REALTIME, &ts);

	tmp = ts.tv_nsec / 1000000000.L;
	tsx->tv_xsec = (uint32_t) (tmp * XANOSEC);
	tsx->tv_sec = ts.tv_sec;
}

static inline void tsu_get_time(struct timespecx *time)
{
	struct nc_tsu_time tsu_time;

	tsu_time = nc_tsu_get_rtr(tsu_comp);
	time->tv_sec = tsu_time.sec;
	time->tv_xsec = tsu_time.fraction >> 34;
}

static inline void tsu_set_time(struct timespecx *time)
{
	struct nc_tsu_time tsu_time;

	tsu_time.sec = time->tv_sec;
	tsu_time.fraction = time->tv_xsec;
	tsu_time.fraction <<= 34;
	nc_tsu_set_rtr(tsu_comp, tsu_time);
}

/*
 * write new INCR value and remember when it was changed
 */
void tsu_write_inc(struct tclock *cl, uint64_t incr)
{
	cl->incrPrev = cl->incr;
	cl->incr = incr;
	nc_tsu_set_inc(tsu_comp, incr);
	cl->incrChangeTime = nc_tsu_get_rtr(tsu_comp);
	cl->incrChanges++;
}

#define FRAC64 ((long double) FRAC * FRAC)   /* 2^64 as a long double */

static inline long double abs_ld(long double x)
{
	return x < 0 ? -x : x;
}

static inline int64_t round_ld(long double x)
{
	return (int64_t) (x < 0 ? x - 0.5L : x + 0.5L);
}

/* INCR value to seconds per TSU clock cycle */
static inline long double inc2s(uint64_t incr)
{
	return incr / FRAC64;
}

static double monotonic_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* t1 - t2 [s] */
static long double tsu_time_diff(struct nc_tsu_time t1, struct nc_tsu_time t2)
{
	return (int32_t) (t1.sec - t2.sec) + ((long double) t1.fraction - (long double) t2.fraction) / FRAC64;
}

/* t + delta [s] */
static struct nc_tsu_time tsu_time_add(struct nc_tsu_time t, long double delta)
{
	int64_t sec = (int64_t) delta;
	long double frac = delta - sec;
	uint64_t f;

	if (frac < 0) {
		frac += 1;
		sec--;
	}
	if (frac >= 1) {
		f = 0;
		sec++;
	} else {
		f = frac * FRAC64;
	}

	t.fraction += f;
	if (t.fraction < f)
		sec++;
	t.sec += sec;
	return t;
}

static struct timespecx tsu2tsx(struct nc_tsu_time t)
{
	struct timespecx tsx;

	tsx.tv_sec = t.sec;
	tsx.tv_xsec = t.fraction >> 34;
	return tsx;
}

/*
 * Detect and select appropriate CLK source for
 * core part of GENERIC TSU.
 */
void select_clk_source()
{
	int32_t sup_clk_sources;
	int i;

	/* get number of supported CLK sources */
	sup_clk_sources = nc_tsu_clk_sources_count(tsu_comp);

	/* automatic selection */
	if (arg_clk_source < 0) {
		/* check supported CLK sources and find first active CLK */
		for (i = sup_clk_sources - 1; i >= 0; i--) {
			nc_tsu_select_clk_source(tsu_comp, i);
			sleep(1);
			if (nc_tsu_clk_is_active(tsu_comp)) {
				syslog(LOG_INFO, "Selected CLK source %i", i);
				return;
			}
		}
		syslog(LOG_INFO, "There is no active CLK source available");
		syslog(LOG_INFO, "Terminating.");
		exit(1);
	/* selection by user */
	} else {
		if (arg_clk_source > (sup_clk_sources - 1)) {
			syslog(LOG_INFO, "Unsupported CLK source %i (highest supported CLK source is %i)",
					arg_clk_source, (sup_clk_sources - 1));
			syslog(LOG_INFO, "Terminating.");
			exit(1);
		} else {
			nc_tsu_select_clk_source(tsu_comp, arg_clk_source);
			syslog(LOG_INFO, "Selected %i CLK source", arg_clk_source);
		}
	}
}

struct timespecx tsx_diff(const struct timespecx t1, const struct timespecx t2)
{
	struct timespecx diff;

	diff.tv_sec = t1.tv_sec - t2.tv_sec;
	diff.tv_xsec = t1.tv_xsec - t2.tv_xsec;

	if (diff.tv_xsec < - (XANOSEC >> 1)) {
		diff.tv_xsec += XANOSEC;
		diff.tv_sec--;
	} else if (diff.tv_xsec > (XANOSEC >> 1)) {
		diff.tv_xsec -= XANOSEC;
		diff.tv_sec++;
	}

	return diff;
}

long double timespecx2us(const struct timespecx t)
{
	return t.tv_sec * 1000000 + xs2us(t.tv_xsec);
}

long double tsx_diff_us(const struct timespecx t1, const struct timespecx t2)
{
	return timespecx2us(t1) - timespecx2us(t2);
}

int get_tsu_sys_timespecx_with_mindiff(struct timespecx *tsu_time, struct timespecx *sys_time)
{
	int j = 0;
	long double min, current;

	struct timespecx tsu0_tsx, tsu1_tsx, sys_tsx;

	min = SYSTEM_TIME_TIMEOUT;

	// spin up CPU before trying for real
	for (j = 0; j < GET_SYSTEM_TIME_SPINUP; j++) {
		sys_get_time(&sys_tsx);
	}

	// try GET_SYSTEM_TIME_REPEAT times, save the best result
	for (j = 0; j < GET_SYSTEM_TIME_REPEAT; j++) {
		tsu_get_time(&tsu0_tsx);
		sys_get_time(&sys_tsx);
		tsu_get_time(&tsu1_tsx);

		current = tsx_diff_us(tsu1_tsx, tsu0_tsx);
		if (current < min) {
			min = current;
			*tsu_time = tsu0_tsx;
			*sys_time = sys_tsx;
		}
	}

	if (min == SYSTEM_TIME_TIMEOUT)
		return 1;
	return 0;
}

/**
 * Will compute new increment, tries to synchronize real time with system time and get their time difference to zero/deviation of measurement
 * @param dTs difference between previous System time and current System time.
 * @param dTr difference between previous Real time and current Real time.
 * @param offset how much is clock behind - difference between current Real time and current System time
 * @param last_inc last increment
 * @return new increment
 */
long double compute_increment(const long double dTs, const long double dTr, const long double offset, const long double last_inc)
{
	const long double ratio = dTs / dTr;
	long double new_inc = ratio * last_inc;

	/* how many times time ticked during last sleep phase */
	const long double freq = dTr / last_inc;
	/* catch up with system time in CONVERGEIN */
	long double correction = ((offset) / (freq * CONVERGEIN));

	/* there is maximum slow down to catch up with offset, avoid setting inc to zero */
	if (correction > 0 && correction / new_inc > 0.5) {
		correction = new_inc / 2;
	}

	new_inc -= correction;

	/* Would not fit into ireg.f (maximum speedup) */
	if (new_inc > INC_MAX) {
		new_inc = INC_MAX;
	}

	return new_inc;
}

/*
 * adjust INC_REG according to diffs between system time and real time
 */
void adj_clock_system(struct tclock *cl)
{
	long double new_inc;
	uint64_t incr;

	/* calculate how much time passed in a card and in a system */
	struct timespecx dTs = tsx_diff(cl->currentSystemTime, cl->lastSystemTime);
	struct timespecx dTr = tsx_diff(cl->currentRealTime, cl->lastRealTime);

	/* calculate how much time is card behind/ahead */
	const long double offset = tsx_diff_us(cl->currentRealTime, cl->currentSystemTime);
	const long double lastOffset = tsx_diff_us(cl->lastRealTime, cl->lastSystemTime);

	printf("TSU-SYS off: %+1.6Lf us (change from prev: %+1.6Lf us)\n", offset, lastOffset - offset);

	/* compute new increment */
	new_inc = compute_increment(timespecx2us(dTs), timespecx2us(dTr), offset, frac64b2nsd(cl->incr) * 1e-9);

	incr = cl->incr;
	tsu_write_inc(cl, double2frac64(new_inc));

	printf("TSU set inc: 0x%02x:%08x (change from prev: %+6d)\n",
			(unsigned int)(cl->incr >> 32), (unsigned int)(cl->incr & 0xFFFFFFFF), (int)(cl->incr - incr));

	printf("TSU inc:     %.9Lf ns, %.6Lf MHz, drift: %+8.3Lf ppm\n",
			frac64b2nsd(cl->incr), 1000.0f/frac64b2nsd(cl->incr),
			(1000000000.f/frac64b2nsd(cl->incr) - cl->tsu_gen_frequency));
}

/*
 * one step of synchronisation to system time
 * returns nonzero when the time measurement failed and should be repeated
 */
int sync_system_once(struct tclock *cl)
{
	struct timespecx tsu_time, sys_time;
	struct timespecx diff;

	if (get_tsu_sys_timespecx_with_mindiff(&tsu_time, &sys_time))
		return 1;

	printf("\n");
	print_tsx("TSU time:    ", tsu_time, " (UTC)\n");
	print_tsx("System time: ", sys_time, " (UTC)\n");

	/* comparison: systime - RTR time */
	diff = tsx_diff(sys_time, tsu_time);
	if (abs(diff.tv_sec) > MAX_DIVERGENCE) {
		struct timespecx tsx;

		printf("Time diverged too much - reseting TSU time to system time\n");
		sys_get_time(&tsx);
		tsu_set_time(&tsx);
		return 0;
	}

	cl->currentRealTime = tsu_time;
	cl->currentSystemTime = sys_time;

	adj_clock_system(cl);

	cl->lastRealTime = tsu_time;
	cl->lastSystemTime = sys_time;

	return 0;
}

void engine_system(struct tclock *cl)
{
	while (RUN) {
		if (sync_system_once(cl))
			continue;

		usleep(SLEEPTIME);
	}
}

/*
 * PPS synchronisation
 *
 * The TSU copies its real-time register (RTR) into the PPS register on each
 * PPS edge. The PPS edge marks a whole second, so:
 *  - the fractional part of the PPS register is the phase error of the TSU,
 *  - the number of TSU clock cycles between two PPS edges is the TSU clock
 *    frequency, measured independently of the INCR value in use.
 * INCR is set to run the TSU at the measured frequency with a slight
 * correction removing the phase error in PPS_CONVERGEIN seconds.
 * Whole seconds are taken from the system time, which has to be
 * accurate to less than half a second.
 * The PPS register is read once per second, shortly after the expected PPS
 * edge. Captures not whole seconds apart are ignored as noise on the input.
 *
 * Modes:
 *  - MODE_AUTO: PPS is used only when it is aligned to the system time
 *    (PPS_AUTO_MAX_OFFSET), otherwise the TSU is synchronised to the system time.
 *  - MODE_PPS: PPS is always used; without PPS the TSU keeps running at the
 *    last measured frequency (holdover).
 *  - MODE_PPS_FREE: as MODE_PPS, for PPS not aligned to UTC (e.g. a free-running
 *    generator): the TSU follows the PPS time scale, whole seconds are set from
 *    the system time at start only.
 */
struct pps_state {
	struct nc_tsu_time last;        /* last read value of the PPS register */
	double next_poll;               /* monotonic time of the next PPS register reading */
	double last_valid;              /* monotonic time of the last PPS capture used for synchronisation */

	struct nc_tsu_time prev;        /* previous PPS capture (PPS candidate when PPS is not active) */
	unsigned prev_incr_changes;     /* number of INCR changes at the time of the previous capture */
	int prev_valid;                 /* new captures have to be whole seconds after the previous one */
	int prev_freq;                  /* the previous capture is usable for frequency measurement */

	long double freq;               /* averaged TSU clock frequency measured by PPS [Hz], 0 = unknown */

	int active;                     /* TSU is synchronised to PPS */
	int fallback;                   /* no usable PPS: holdover or synchronisation to system time */
	int rejected;                   /* auto mode: PPS is present, but not aligned to system time */
	double next_sys_sync;           /* monotonic time of the next system time synchronisation */
};

/* TSU time with the corresponding system and monotonic time */
struct tsu_snapshot {
	struct nc_tsu_time tsu;
	struct timespecx sys;
	double mono;
};

static void tsu_snapshot(struct tsu_snapshot *s)
{
	s->mono = monotonic_s();
	sys_get_time(&s->sys);
	s->tsu = nc_tsu_get_rtr(tsu_comp);
}

static void sleep_until(double t)
{
	struct timespec ts;

	ts.tv_sec = (time_t) t;
	ts.tv_nsec = (t - ts.tv_sec) * 1e9;
	if (ts.tv_nsec > 999999999)
		ts.tv_nsec = 999999999;
	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

static void pps_set_prev(struct tclock *cl, struct pps_state *ps, struct nc_tsu_time pps)
{
	ps->prev = pps;
	ps->prev_incr_changes = cl->incrChanges;
	ps->prev_valid = 1;
	ps->prev_freq = 1;
}

/* nonzero when the capture is whole seconds after the previous one */
static int pps_consistent(struct pps_state *ps, struct nc_tsu_time pps)
{
	const long double dt = tsu_time_diff(pps, ps->prev);
	const int64_t secs = round_ld(dt);

	return secs >= 1 && abs_ld(dt - secs) <= PPS_INTERVAL_TOL * secs;
}

/*
 * measure TSU clock frequency between the previous and the current PPS capture
 */
static void pps_measure_freq(struct tclock *cl, struct pps_state *ps, struct nc_tsu_time pps)
{
	const long double dt = tsu_time_diff(pps, ps->prev);
	const int64_t secs = round_ld(dt);
	const unsigned changes = cl->incrChanges - ps->prev_incr_changes;
	long double before, freq;

	if (changes == 0) {
		freq = dt / inc2s(cl->incr);
	} else if (changes == 1) {
		/* INCR has been changed in the interval: count clock cycles before and after the change */
		before = tsu_time_diff(cl->incrChangeTime, ps->prev);
		if (before < 0)
			before = 0;
		else if (before > dt)
			before = dt;

		freq = (dt - before) / inc2s(cl->incr);
		if (before > 0)
			freq += before / inc2s(cl->incrPrev);
	} else {
		printf("INCR changed %u times in PPS interval, frequency not measured\n", changes);
		return;
	}
	freq /= secs;

	if (ps->freq == 0)
		ps->freq = freq;
	else
		ps->freq += PPS_FREQ_WEIGHT * (freq - ps->freq);

	printf("TSU freq:    %.6Lf MHz measured, %.6Lf MHz averaged (%+.3Lf ppm from nominal)\n",
			freq / 1e6, ps->freq / 1e6, (ps->freq / cl->tsu_gen_frequency - 1) * 1e6);
}

/*
 * synchronise TSU to a PPS capture
 * returns nonzero when the capture is not used for synchronisation
 */
static int pps_process(struct tclock *cl, struct pps_state *ps, struct nc_tsu_time pps, const struct tsu_snapshot *now)
{
	long double delay, phase, sys_off, new_inc;
	int64_t sys_sec;
	uint32_t label;
	int32_t dsec = 0;
	uint64_t incr;
	const char *note = "";

	print_tsx("\nPPS capture: ", tsu2tsx(pps), " (UTC)\n");

	/* the capture should hold a whole second plus the input and capture delay */
	delay = PPS_CAPTURE_DELAY * inc2s(cl->incr) + arg_pps_offset;
	label = pps.sec + (pps.fraction >> 63);
	phase = (long double) (int64_t) pps.fraction / FRAC64 - delay;
	if (phase < -0.5) {
		phase += 1;
		label--;
	} else if (phase >= 0.5) {
		phase -= 1;
		label++;
	}

	/* whole second of the PPS edge according to the system time */
	sys_off = (long double) now->sys.tv_xsec / XANOSEC - tsu_time_diff(now->tsu, pps) - delay;
	sys_sec = round_ld(sys_off);
	sys_off -= sys_sec;

	if (arg_mode == MODE_AUTO && abs_ld(sys_off) > PPS_AUTO_MAX_OFFSET)
		note = " (not aligned, PPS not used)";
	else if (arg_mode != MODE_PPS_FREE && abs_ld(sys_off) < PPS_LABEL_MARGIN)
		dsec = (int32_t) ((uint32_t) now->sys.tv_sec + (uint32_t) sys_sec - label);
	else if (arg_mode != MODE_PPS_FREE)
		note = " (not aligned, TSU seconds not checked)";

	printf("PPS edge:    %+.3Lf us from system time second%s\n", sys_off * 1e6, note);
	printf("PPS phase:   %+.3Lf ns\n", phase * 1e9);

	/* auto mode uses only PPS aligned to the system time */
	if (arg_mode == MODE_AUTO) {
		if (abs_ld(sys_off) > PPS_AUTO_MAX_OFFSET) {
			if (!ps->rejected)
				syslog(LOG_INFO, "PPS is %+.3Lf ms from system time second - PPS not used", sys_off * 1e3);
			ps->rejected = 1;
			return 1;
		}
		ps->rejected = 0;
	}

	if (!ps->active) {
		syslog(LOG_INFO, "PPS signal detected - synchronising TSU to PPS");
		ps->active = 1;
		ps->fallback = 0;
	}

	if (ps->prev_freq)
		pps_measure_freq(cl, ps, pps);

	pps_set_prev(cl, ps, pps);

	/* the TSU frequency has to be known before any correction */
	if (ps->freq == 0)
		return 0;

	if (dsec != 0 || abs_ld(phase) > PPS_STEP_THRESHOLD) {
		struct nc_tsu_time rtr;
		long double step;
		double t0, t1;

		t0 = monotonic_s();
		rtr = nc_tsu_get_rtr(tsu_comp);
		t1 = monotonic_s();

		/* add the error gathered since the capture, if TSU runs at a wrong rate (e.g. after system time sync) */
		step = dsec - phase - tsu_time_diff(rtr, pps) * (1 - 1 / (inc2s(cl->incr) * ps->freq));
		/* the TSU time runs between RTR read and write, the read takes most of it */
		nc_tsu_set_rtr(tsu_comp, tsu_time_add(rtr, step + (t1 - t0)));
		syslog(LOG_INFO, "Stepping TSU time by %+.9Lf s to PPS", step);

		/* the capture stays comparable with the next one, but the interval is not usable for frequency measurement */
		ps->prev = tsu_time_add(pps, step);
		ps->prev_freq = 0;
		phase = 0;
	}

	/* run at the measured frequency, remove the phase error in PPS_CONVERGEIN */
	new_inc = (1 - phase / PPS_CONVERGEIN) / ps->freq;
	if (new_inc > INC_MAX)
		new_inc = INC_MAX;

	incr = cl->incr;
	tsu_write_inc(cl, double2frac64(new_inc));

	printf("TSU set inc: 0x%02x:%08x (change from prev: %+6d)\n",
			(unsigned int)(cl->incr >> 32), (unsigned int)(cl->incr & 0xFFFFFFFF), (int)(cl->incr - incr));
	return 0;
}

/*
 * handle a new value of the PPS register
 * returns nonzero when the capture is not used for synchronisation
 */
static int pps_capture(struct tclock *cl, struct pps_state *ps, struct nc_tsu_time pps)
{
	struct tsu_snapshot now;
	long double elapsed;

	tsu_snapshot(&now);

	/* read the PPS register again shortly after the next expected PPS edge */
	elapsed = tsu_time_diff(now.tsu, pps);
	if (elapsed < 0 || elapsed > 1)
		elapsed = 0;
	ps->next_poll = now.mono - elapsed + 1 + PPS_POLL_MARGIN;

	/* PPS captures are whole seconds apart, other captures are noise on the PPS input */
	if (!ps->prev_valid || !pps_consistent(ps, pps)) {
		if (ps->active) {
			printf("\nPPS capture is not whole seconds after the previous one, ignoring\n");
		} else {
			/* PPS candidate, used when the next capture confirms it */
			pps_set_prev(cl, ps, pps);
		}
		return 1;
	}

	if (pps_process(cl, ps, pps, &now)) {
		pps_set_prev(cl, ps, pps);
		return 1;
	}
	return 0;
}

void engine_pps(struct tclock *cl)
{
	struct pps_state ps;
	struct nc_tsu_time pps;
	double now, wake;

	memset(&ps, 0, sizeof(ps));
	ps.last = nc_tsu_get_pps(tsu_comp);
	ps.last_valid = monotonic_s();
	ps.next_poll = ps.last_valid + PPS_POLL_IDLE;

	while (RUN) {
		wake = ps.next_poll;
		if (ps.fallback && arg_mode == MODE_AUTO && ps.next_sys_sync < wake)
			wake = ps.next_sys_sync;
		sleep_until(wake);
		if (!RUN)
			break;

		now = monotonic_s();
		if (now >= ps.next_poll) {
			pps = nc_tsu_get_pps(tsu_comp);
			if (pps.sec != ps.last.sec || pps.fraction != ps.last.fraction) {
				ps.last = pps;
				if (pps_capture(cl, &ps, pps) == 0)
					ps.last_valid = now;
			} else {
				ps.next_poll = now + (ps.active ? PPS_POLL_RETRY : PPS_POLL_IDLE);
			}
		}

		if (!ps.fallback && now - ps.last_valid > PPS_LOST_TIMEOUT) {
			ps.active = 0;
			ps.fallback = 1;
			/* returning PPS has to be confirmed again */
			ps.prev_valid = 0;
			if (arg_mode == MODE_AUTO) {
				syslog(LOG_INFO, "No usable PPS signal - synchronising TSU to system time");
				get_tsu_sys_timespecx_with_mindiff(&cl->lastRealTime, &cl->lastSystemTime);
				ps.next_sys_sync = now + SLEEPTIME / 1e6;
			} else if (ps.freq != 0) {
				syslog(LOG_INFO, "No PPS signal - holdover at the last measured frequency");
				tsu_write_inc(cl, double2frac64(1 / ps.freq));
			} else {
				syslog(LOG_INFO, "No PPS signal - waiting for PPS, TSU runs at nominal frequency");
			}
		} else if (ps.fallback && arg_mode == MODE_AUTO && now >= ps.next_sys_sync) {
			ps.next_sys_sync = now + (sync_system_once(cl) ? 0.01 : SLEEPTIME / 1e6);
		}
	}
}

void tsu_init(struct tclock *cl)
{
	struct timespecx tsx;

	/* syslog init  */
	openlog(PROGNAME, LOG_PERROR, LOG_DAEMON);

	select_clk_source();

	cl->tsu_gen_frequency = nc_tsu_get_frequency(tsu_comp);

	if (cl->tsu_gen_frequency <= 0) {
		syslog(LOG_INFO, "Component frequency is not valid.");
		syslog(LOG_INFO, "Terminating.");
		exit(1);
	}

	syslog(LOG_INFO, "Component core frequency: %f MHz", cl->tsu_gen_frequency / 1E6f);

	if (arg_mode != MODE_SYSTEM && nc_tsu_pps_sources_count(tsu_comp) == 0) {
		if (arg_mode != MODE_AUTO) {
			syslog(LOG_INFO, "TSU has no PPS input.");
			syslog(LOG_INFO, "Terminating.");
			exit(1);
		}
		syslog(LOG_INFO, "TSU has no PPS input - synchronising TSU to system time");
		arg_mode = MODE_SYSTEM;
	}

	if (arg_mode == MODE_SYSTEM)
		syslog(LOG_INFO, "Synchronisation mode: %s", mode_names[arg_mode]);
	else
		syslog(LOG_INFO, "Synchronisation mode: %s (PPS input delay %.3Lf ns)", mode_names[arg_mode], arg_pps_offset * 1e9);

	/* init TSU increment to reasonable value */
	cl->incr = double2frac64(1. / cl->tsu_gen_frequency);
	nc_tsu_set_inc(tsu_comp, cl->incr);

	/* init TSU time to current system time */
	sys_get_time(&tsx);
	tsu_set_time(&tsx);

	nc_tsu_enable(tsu_comp);
	syslog(LOG_INFO, "TSU enabled - start generating valid timestamps");

	/* run in background */
	if (!arg_debug) {
		printf("Moving to background\n\n");
		/* no chdir, std redirection to /dev/null */
		if (daemon(1, 0) < 0) {
			perror("daemon() failed");
			exit(1);
		}
	}
}

void tsu_deinit()
{
	if (dev) {
		if (tsu_comp) {
			nc_tsu_disable(tsu_comp);
			nc_tsu_unlock(tsu_comp);
			nc_tsu_close(tsu_comp);
			tsu_comp = NULL;

			syslog(LOG_INFO, "TSU disabled - stop generating valid timestamps");
		}

		nfb_close(dev);
		dev = NULL;
	}

	syslog(LOG_INFO, "Terminating.");
	closelog();
}

void tsu_stop(int signum)
{
	printf("Stopping " PROGNAME "...\n");
	RUN = 0;
	signal(signum, tsu_stop);
}

#define ARGUMENTS              "c:d:i:m:o:Dh"

void usage()
{
	printf("Usage: %s [-Dh] [-c source] [-d path] [-i index] [-m mode] [-o offset]\n", PROGNAME);
	printf("-c source    Select CLK source (higher the number -> more accurate CLK source)\n");
	printf("-d path      Use device file, instead of default %s\n", nfb_default_dev_path());
	printf("-i index     Set index of the TSU component [default: 0]\n");
	printf("-m mode      Synchronisation mode [default: auto]:\n");
	printf("               system   - synchronise TSU to system time\n");
	printf("               auto     - synchronise TSU to PPS when it is aligned to system time,\n");
	printf("                          otherwise to system time\n");
	printf("               pps      - synchronise TSU to PPS only, keep the last measured frequency\n");
	printf("                          without PPS; whole seconds are taken from system time\n");
	printf("               pps-free - as pps, for PPS not aligned to UTC (e.g. free-running\n");
	printf("                          generator); whole seconds are set at start only\n");
	printf("-o offset    PPS input delay in ns, e.g. cable delay or pulse width [default: 0]\n");
	printf("-D           Debug mode (run in foreground)\n");
	printf("-h           Show this text\n");
}

int main(int argc, char *argv[])
{
	const char *path = nfb_default_dev_path();
	int c;
	long param;
	int index = 0;

	while ((c = getopt(argc, argv, ARGUMENTS)) != -1) {
		switch (c) {
			case 'c': /* Select source CLK signal */
				if (nc_strtol(optarg, &param) || param > 1 || param < 0)
					errx(EINVAL, "Invalid CLK source. Please specify number 0 or 1.");
				arg_clk_source = param;
				break;

			case 'd':
				path = optarg;
				break;

			case 'i':
				if (nc_strtol(optarg, &param) || param < 0)  {
					errx(EXIT_FAILURE, "Wrong index.");
				}
				index = param;
				break;

			case 'm': /* Synchronisation mode */
				for (param = 0; param < MODE_COUNT; param++) {
					if (strcmp(optarg, mode_names[param]) == 0)
						break;
				}
				if (param == MODE_COUNT)
					errx(EXIT_FAILURE, "Unknown mode '%s'.", optarg);
				arg_mode = param;
				break;

			case 'o': { /* PPS input delay */
				char *end;
				double offset = strtod(optarg, &end);

				if (end == optarg || *end != '\0')
					errx(EXIT_FAILURE, "Wrong PPS input delay.");
				arg_pps_offset = offset * 1e-9L;
				break;
			}

			case 'D': /* Set debug mode */
				arg_debug = 1;
				break;

			case 'h':
				usage();
				return 0;

			default:
				errx(1, "unknown argument -%c", optopt);
		}
	}
	argc -= optind;
	argv += optind;

	if (argc != 0) {
		errx(0, "extra argument");
		return 1;
	}

	if (arg_pps_offset != 0 && arg_mode == MODE_SYSTEM)
		errx(EXIT_FAILURE, "Option -o requires a PPS mode (auto, pps or pps-free).");

	/* register TSU_CV2 component deinit function while interrupted or when error */
	signal(SIGHUP, tsu_stop);
	signal(SIGQUIT, tsu_stop);
	signal(SIGINT, tsu_stop);
	signal(SIGTERM, tsu_stop);
	atexit(tsu_deinit);

	/* attach device and map address spaces */
	dev = nfb_open(path);
	if (dev == NULL) {
		errx(1, "nfb_open failed");
	}

	int node = nfb_comp_find(dev, COMP_NETCOPE_TSU, index);
	if (node < 0) {
		errx(1, "cannot find TSU in DeviceTree");
	}

	tsu_comp = nc_tsu_open(dev, node);
	if (tsu_comp == NULL) {
		errx(1, "cannot open TSU");
	}

	if (!nc_tsu_lock(tsu_comp)) {
		errx(1, "Getting lock for TSU failed. Another instance of %s is probably running.", PROGNAME);
	}

	tsu_init(&ptm_clock);

	if (arg_mode == MODE_SYSTEM)
		engine_system(&ptm_clock);
	else
		engine_pps(&ptm_clock);

	/* deinit is performed using atexit */

	return 0;
}

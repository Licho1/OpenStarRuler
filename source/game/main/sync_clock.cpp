#include "main/sync_clock.h"
#include "main/test_runner.h"
#include "main/references.h"
#include "main/logging.h"
#include "obj/lock.h"
#include "util/format.h"
#include "threads.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <vector>
#include <stdio.h>
#include <stdlib.h>
#ifdef _MSC_VER
#define NOMINMAX
#include <Windows.h>
#pragma comment(lib, "winmm.lib")
#endif

extern bool objectPassRunning();
extern bool projectileRoundDone();

namespace sync_clock {

bool enabled = false;
bool stats = false;
double step = 1.0 / 16.0;
double stuckTimeout = 60.0;

//Counts values up to 60 s in groups of 0.01 s
struct Histogram {
	std::vector<unsigned> counts;
	unsigned long long total = 0;
	double highest = 0, sum = 0;

	void add(double value) {
		if(counts.empty())
			counts.resize(6001, 0);
		int index = std::min(std::max((int)(value * 100.0 + 0.5), 0), 6000);
		++counts[index];
		++total;
		sum += value;
		highest = std::max(highest, value);
	}

	double percentile(double part) const {
		unsigned long long limit = (unsigned long long)(part * (double)total), seen = 0;
		for(size_t i = 0; i < counts.size(); ++i) {
			seen += counts[i];
			if(seen > limit)
				return (double)i / 100.0;
		}
		return highest;
	}

	void print(const std::string& name) const {
		::print("[CLOCK] %s ticks=%llu gap_median=%.2f gap_p95=%.2f gap_max=%.2f game_seconds=%.0f",
			name.c_str(), total, percentile(0.5), percentile(0.95), highest, sum);
	}
};

struct Participant {
	std::string name;
	double lastRun, next;
	Histogram gaps;
};

static threads::Mutex partMutex;
static std::vector<Participant*> parts;
static std::vector<std::pair<std::string, Histogram>> finishedParts;

static Histogram objectGaps, projectileGaps;
static double lostFrameTime = 0;
static std::atomic<double> objectTime(-1e30), projectileTime(1e30), projectileRound(1e30);

static double credit = 0;
//Real seconds that the clock waited, for each reason
static std::map<std::string, double> waits;
static unsigned long long steps = 0, messageSkips = 0;

static double realTime() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

Participant* add(const std::string& name, double time) {
	Participant* part = new Participant();
	part->name = name;
	//Due at once, so the clock waits for its first call
	part->lastRun = -1e30;
	part->next = time;
	threads::Lock lock(partMutex);
	parts.push_back(part);
	return part;
}

void remove(Participant* part) {
	threads::Lock lock(partMutex);
	parts.erase(std::remove(parts.begin(), parts.end(), part), parts.end());
	if(stats && part->gaps.total != 0)
		finishedParts.push_back(std::make_pair(part->name, part->gaps));
	delete part;
}

void ran(Participant* part, double time, double delta, double next) {
	threads::Lock lock(partMutex);
	part->lastRun = time;
	part->next = next;
	if(stats && delta > 0)
		part->gaps.add(delta);
}

void objectsStarted(double time) {
	double prev = objectTime.exchange(time);
	if(stats && prev >= 0 && time > prev)
		objectGaps.add(time - prev);
}

void projectilesStarted(double time, bool empty) {
	if(empty) {
		projectileRound = time;
		projectileTime = time;
		return;
	}
	//The round before this one is complete now
	double prev = projectileRound.exchange(time);
	projectileTime = prev;
	if(stats && prev >= 0 && time > prev && prev < 1e29)
		projectileGaps.add(time - prev);
}

void projectilesStopped() {
	projectileRound = 1e30;
	projectileTime = 1e30;
}

void frameTime(double passed, double used) {
	if(passed > used)
		lostFrameTime += passed - used;
}

//Returns what the clock waits for, or an empty string
static std::string waitingFor(double time) {
	{
		threads::Lock lock(partMutex);
		for(auto it = parts.begin(); it != parts.end(); ++it) {
			Participant* part = *it;
			if(part->next <= time && part->lastRun < time)
				return part->name;
		}
	}
	if(getLockCount() != 0 && !Object::GALAXY_CREATION && (objectTime < time || objectPassRunning()))
		return "objects";
	if(projectileTime < time && !(projectileRound >= time && projectileRoundDone()))
		return "projectiles";
	return "";
}

static void stuck(double time, const std::string& what) {
	fprintf(stdout, "[CLOCK] STUCK: the game clock waited longer than %.0f seconds at %.3f for: %s\n", stuckTimeout, time, what.c_str());
	fflush(stdout);
	flushLog();
#ifdef _MSC_VER
	TerminateProcess(GetCurrentProcess(), test::EC_Timeout);
#endif
	_exit(test::EC_Timeout);
}

double advance(double gameTime, double elapsed, double speed) {
	static double waitStart = 0, lastCall = 0;
	double now = realTime();
	//Loading and saving do not count as waiting
	if(waitStart == 0 || now - lastCall > 5.0)
		waitStart = now;
	lastCall = now;

	//Do not make up for lost real time with many fast steps
	credit = std::min(credit + elapsed * speed, step * 4.0);
	if(credit < step) {
		//More frames before the next step would only use up the processor
		threads::sleep((unsigned)std::min(std::max((step - credit) / speed * 1000.0, 1.0), 20.0));
		return gameTime;
	}

	//The main loop must go on, because it also runs the scripts of the client
	double end = now + 0.02;
	std::string what;
	unsigned looks = 0;
	while(true) {
		double before = now;
		now = realTime();
		if(stats && !what.empty())
			waits[what] += now - before;
		what = waitingFor(gameTime);
		if(what.empty()) {
			//Calls between objects and empires come last. They may never stop completely, so do not wait forever.
			if(!hasRemainingMessages())
				break;
			if(now - waitStart > 1.0) {
				++messageSkips;
				break;
			}
			what = "messages";
		}
		if(now > end) {
			lastCall = now;
			if(now - waitStart > stuckTimeout)
				stuck(gameTime, what);
			return gameTime;
		}
		threads::sleep(++looks < 20 ? 0 : 1);
	}

	waitStart = 0;
	credit -= step;
	++steps;
	return gameTime + step;
}

void reset(double gameTime) {
	credit = 0;
	//Objects tick for the first time after the first step
	objectTime = gameTime;
#ifdef _MSC_VER
	//Waiting threads sleep for 1 ms. Without this Windows makes that up to 16 ms.
	if(enabled)
		timeBeginPeriod(1);
#endif
}

void printStats() {
	if(!stats)
		return;
	print("[CLOCK] mode=%s step=%.4f steps=%llu message_skips=%llu lost_frame_time=%.1f",
		enabled ? "sync" : "real", enabled ? step : 0.0, steps, messageSkips, lostFrameTime);
	for(auto it = waits.begin(); it != waits.end(); ++it)
		print("[CLOCK] waited for %s: %.1f real seconds", it->first.c_str(), it->second);
	threads::Lock lock(partMutex);
	for(auto it = parts.begin(); it != parts.end(); ++it) {
		if((*it)->gaps.total != 0)
			(*it)->gaps.print((*it)->name);
	}
	for(auto it = finishedParts.begin(); it != finishedParts.end(); ++it)
		it->second.print(it->first + "(ended)");
	if(objectGaps.total != 0)
		objectGaps.print("objects");
	if(projectileGaps.total != 0)
		projectileGaps.print("projectiles");
}

};

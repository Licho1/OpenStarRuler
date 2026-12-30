#pragma once
#include <string>

//The game clock normally follows the real clock and does not wait for anybody. On a busy PC the AI, the
//objects and the projectiles then get fewer and longer ticks per game minute, so the result of a test
//game depends on the load of the PC.
//
//  --sync-clock [STEP]  The game clock moves in fixed steps (default 1/16 s of game time). It waits
//                       until everything that is due has finished its work for the current time. The
//                       game speed is then the highest speed: a busy PC needs more real time, but
//                       the number of ticks stays the same.
//  --clock-stats        Print how much game time passed between ticks when the tests end.
//
//Both work only in headless runs. Without them the game behaves as before.
namespace sync_clock {

extern bool enabled;
extern bool stats;
extern double step;
//Real seconds that the clock may wait before the process ends with an error
extern double stuckTimeout;

//One server script thread, for example the AI of one empire
struct Participant;
Participant* add(const std::string& name, double time);
void remove(Participant* part);
//The thread finished a call that started at 'time'. It wants the next call at 'next'.
void ran(Participant* part, double time, double delta, double next);

//All objects had their chance to tick at this time
void objectsStarted(double time);
//A new round of projectile ticks starts, or there are no projectiles
void projectilesStarted(double time, bool empty);
void projectilesStopped();
//The main server script tick lost this much game time, because a frame was too long
void frameTime(double passed, double used);

//The new game time. 'elapsed' is the real time since the last call, multiplied by the game speed.
double advance(double gameTime, double elapsed);
//Call after a new game or a loaded save sets the game time
void reset(double gameTime);

void printStats();

};

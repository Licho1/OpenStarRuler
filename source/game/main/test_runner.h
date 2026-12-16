#pragma once
#include <string>

//Headless test support.
//
//  --headless         The game window is created hidden. Sound, Steam, autosave,
//                     mouse capture and window flashing are off.
//  --test [FILTER]    Start a new game and run the script tests whose name
//                     matches FILTER (default "*"), then quit with an exit code.
//
//A script test is a global function in a server script module whose name
//starts with "tests." (files in scripts/server/tests/). Two forms:
//  void test_name()               Runs once.
//  bool test_name(double elapsed) Runs once per frame until it returns true.
//                                 'elapsed' is game time since the test began.
//Scripts report results with testCheck(), testFail() and testLog().

namespace test {

enum ExitCode {
	EC_Passed = 0,
	EC_Failed = 1,
	EC_NoTests = 2,
	EC_Timeout = 3,
	EC_ScriptErrors = 4,
};

extern bool headless;
extern bool active;
//Register mods only from <profile>/mods
extern bool profileModsOnly;
extern std::string filter;
//Real seconds a single test may run before it fails
extern double testTimeout;
//Real seconds the whole process may run before it is killed
extern double processTimeout;
extern int exitCode;

//Counted by the script engine, reported at the end
extern volatile int scriptCompileErrors;
extern volatile int scriptExceptions;

//Start the watchdog thread that ends the process after processTimeout
void startWatchdog();

//Call once per frame while the game runs. Sets game_state to GS_Quit when done.
void tick();

//Folder for testScreenshot() images (default: <profile>/screenshots)
extern std::string screenshotDir;

//Call after a frame is rendered, before the buffers are swapped.
//Saves the screenshots that scripts requested.
void onFrameRendered();

//Script bindings (all engines)
void RegisterTestBinds();

};

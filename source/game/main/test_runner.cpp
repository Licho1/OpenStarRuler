#include "main/sync_clock.h"
#include "main/test_runner.h"
#include "main/references.h"
#include "main/logging.h"
#include "main/tick.h"
#include "scripts/manager.h"
#include "scripts/binds.h"
#include "scripts/script_bind.h"
#include "util/format.h"
#include "str_util.h"
#include "files.h"
#include "image.h"
#include "obj/object.h"
#include "render/driver.h"
#include "threads.h"
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include <fstream>
#include <chrono>
#ifdef _MSC_VER
#include <Windows.h>
#endif

namespace test {

bool headless = false;
bool active = false;
bool profileModsOnly = false;
std::string filter = "*";
double testTimeout = 120.0;
double processTimeout = 600.0;
int exitCode = EC_Passed;
std::string screenshotDir;

static threads::Mutex shotMutex;
static std::vector<std::string> pendingShots;
static Object* cameraFocus = nullptr;
static double cameraDistance = 0;

volatile int scriptCompileErrors = 0;
volatile int scriptExceptions = 0;

struct TestCase {
	std::string name;
	asIScriptFunction* func = nullptr;
	bool repeating = false;
	bool done = false;
	bool passed = true;
	unsigned checks = 0;
	double realStart = 0, gameStart = 0, realTime = 0;
	std::vector<std::string> failures;
};

enum RunnerState {
	RS_Discover,
	RS_Running,
	RS_Finished,
};

static RunnerState state = RS_Discover;
static std::vector<TestCase> tests;
static unsigned current = 0;
static threads::Mutex resultMutex;
static std::vector<std::string> globalFailures;
static unsigned globalChecks = 0;
static volatile bool finished = false;

static TestCase* currentTest() {
	if(state != RS_Running || current >= tests.size())
		return nullptr;
	return &tests[current];
}

static void out(const std::string& line) {
	//print() writes to stdout, log.txt and the console
	print("%s", line.c_str());
	fflush(stdout);
}

static bool matchesFilter(const std::string& name) {
	std::vector<std::string> parts;
	split(filter, parts, ',', true);
	if(parts.empty())
		return true;
	for(auto& p : parts) {
		if(p.empty())
			continue;
		if(match(name.c_str(), p.c_str()))
			return true;
		//Allow a filter without wildcards to match part of a name
		if(p.find('*') == std::string::npos && name.find(p) != std::string::npos)
			return true;
	}
	return false;
}

static void discover() {
	tests.clear();
	auto* man = devices.scripts.server;
	if(!man)
		return;

	asIScriptEngine* engine = man->engine;
	int boolType = asTYPEID_BOOL;
	int doubleType = asTYPEID_DOUBLE;

	for(auto it = man->modules.begin(); it != man->modules.end(); ++it) {
		const std::string& modName = it->first;
		if(modName.compare(0, 6, "tests.") != 0)
			continue;
		scripts::Module* mod = it->second;
		if(!mod || !mod->module) {
			TestCase tc;
			tc.name = modName.substr(6) + ".<compile>";
			tc.done = true;
			tc.passed = false;
			tc.failures.push_back("Test module did not compile.");
			tests.push_back(tc);
			continue;
		}

		asIScriptModule* asMod = mod->module;
		for(asUINT i = 0, cnt = asMod->GetFunctionCount(); i < cnt; ++i) {
			asIScriptFunction* func = asMod->GetFunctionByIndex(i);
			std::string fname = func->GetName();
			if(fname.compare(0, 5, "test_") != 0)
				continue;

			TestCase tc;
			tc.name = modName.substr(6) + "." + fname.substr(5);
			tc.func = func;

			int ret = func->GetReturnTypeId();
			asUINT params = func->GetParamCount();
			if(ret == asTYPEID_VOID && params == 0) {
				tc.repeating = false;
			}
			else if(ret == boolType && params == 1) {
				int ptype = 0;
				func->GetParam(0, &ptype);
				if(ptype != doubleType) {
					tc.func = nullptr;
				}
				tc.repeating = true;
			}
			else {
				tc.func = nullptr;
			}

			if(!matchesFilter(tc.name))
				continue;

			if(!tc.func) {
				tc.done = true;
				tc.passed = false;
				tc.failures.push_back(std::string("Bad signature '") + func->GetDeclaration()
					+ "'. Use 'void test_x()' or 'bool test_x(double elapsed)'.");
			}
			tests.push_back(tc);
		}
	}
	(void)engine;
}

static void failTest(TestCase& tc, const std::string& msg) {
	tc.passed = false;
	tc.failures.push_back(msg);
	out(format("[TEST] FAIL $1: $2", tc.name, msg));
}

static void finishTest(TestCase& tc) {
	tc.done = true;
	tc.realTime = devices.driver->getAccurateTime() - tc.realStart;
	if(tc.passed)
		out(format("[TEST] PASS $1 ($2 checks, $3s)", tc.name, tc.checks, toString(tc.realTime, 2)));
	else
		out(format("[TEST] FAILED $1 ($2s)", tc.name, toString(tc.realTime, 2)));
}

static void writeResults() {
	std::ofstream file(path_join(getProfileRoot(), "test_results.txt"), std::ofstream::trunc | std::ofstream::out);
	for(auto& tc : tests) {
		file << (tc.passed ? "PASS " : "FAIL ") << tc.name << "\n";
		for(auto& f : tc.failures)
			file << "  " << f << "\n";
	}
	for(auto& f : globalFailures)
		file << "FAIL <outside test>: " << f << "\n";
	file << "compile_errors " << scriptCompileErrors << "\n";
	file << "script_exceptions " << scriptExceptions << "\n";
	file << "exit_code " << exitCode << "\n";
}

static void finishRun() {
	unsigned passed = 0, failed = 0;
	for(auto& tc : tests) {
		if(tc.passed)
			++passed;
		else
			++failed;
	}
	failed += (unsigned)globalFailures.size();

	if(scriptCompileErrors > 0)
		exitCode = EC_ScriptErrors;
	else if(failed > 0)
		exitCode = EC_Failed;
	else if(tests.empty())
		exitCode = EC_NoTests;
	else
		exitCode = EC_Passed;

	sync_clock::printStats();
	out(format("[TEST] SUMMARY passed=$1 failed=$2 compile_errors=$3 script_exceptions=$4 exit_code=$5",
		passed, failed, (int)scriptCompileErrors, (int)scriptExceptions, exitCode));
	if(tests.empty())
		out(format("[TEST] No tests match filter '$1'. Tests are 'test_*' functions in scripts/server/tests/.", filter));

	writeResults();
	flushLog();
	finished = true;
	state = RS_Finished;
	game_state = GS_Quit;
}

void tick() {
	if(!active || state == RS_Finished)
		return;
	if(!game_running || !devices.scripts.server)
		return;

	if(state == RS_Discover) {
		discover();
		out(format("[TEST] Running $1 test(s), filter '$2'", (unsigned)tests.size(), filter));
		if(scriptCompileErrors > 0)
			out(format("[TEST] $1 script module(s) failed to compile; see the log above.", (int)scriptCompileErrors));
		state = RS_Running;
		current = 0;
	}

	double now = devices.driver->getAccurateTime();
	while(current < tests.size()) {
		TestCase& tc = tests[current];
		if(tc.done) {
			//Failed during discovery
			out(format("[TEST] FAIL $1: $2", tc.name, tc.failures.empty() ? std::string() : tc.failures[0]));
			++current;
			continue;
		}

		bool starting = tc.realStart == 0;
		if(starting) {
			tc.realStart = now;
			tc.gameStart = devices.driver->getGameTime();
		}

		int prevExceptions = scriptExceptions;
		bool finishedTest = false;
		{
			scripts::Call cl = devices.scripts.server->call(tc.func);
			if(!cl.valid()) {
				failTest(tc, "Could not prepare a script context.");
				finishedTest = true;
			}
			else {
				bool result = false;
				bool ok;
				if(tc.repeating) {
					cl.push(devices.driver->getGameTime() - tc.gameStart);
					ok = cl.call(result);
				}
				else {
					ok = cl.call();
				}

				if(!ok) {
					std::string msg = "Script exception";
					if(cl.ctx && cl.ctx->GetState() == asEXECUTION_EXCEPTION) {
						msg += ": ";
						msg += cl.ctx->GetExceptionString();
						const char* section = nullptr;
						int line = cl.ctx->GetExceptionLineNumber(nullptr, &section);
						if(section)
							msg += format(" ($1:$2)", section, line);
					}
					failTest(tc, msg);
					finishedTest = true;
				}
				else if(!tc.repeating || result) {
					finishedTest = true;
				}
			}
		}
		(void)prevExceptions;

		if(!finishedTest && now - tc.realStart > testTimeout) {
			failTest(tc, format("Timed out after $1 real seconds (game time $2s).",
				toString(testTimeout, 0), toString(devices.driver->getGameTime() - tc.gameStart, 1)));
			finishedTest = true;
		}

		if(finishedTest) {
			finishTest(tc);
			++current;
			//Start the next test on the next frame so the game state can settle
			return;
		}
		return;
	}

	finishRun();
}

#ifdef _MSC_VER
static threads::threadreturn threadcall watchdog(void*) {
#else
static threads::threadreturn watchdog(void*) {
#endif
	//devices.driver does not exist yet when this starts
	auto start = std::chrono::steady_clock::now();
	while(!finished) {
		threads::sleep(250);
		if(finished)
			break;
		double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		if(elapsed > processTimeout) {
			fprintf(stdout, "[TEST] WATCHDOG: process ran longer than %.0f seconds, exiting.\n", processTimeout);
			fflush(stdout);
			exitCode = EC_Timeout;
			{
				std::ofstream file(path_join(getProfileRoot(), "test_results.txt"), std::ofstream::app | std::ofstream::out);
				file << "WATCHDOG timeout\nexit_code " << EC_Timeout << "\n";
			}
			flushLog();
#ifdef _MSC_VER
			TerminateProcess(GetCurrentProcess(), EC_Timeout);
#endif
			_exit(EC_Timeout);
		}
	}
	return 0;
}

void startWatchdog() {
	if(processTimeout > 0)
		threads::createThread(watchdog, nullptr);
}

static std::string safeFileName(const std::string& name) {
	std::string out;
	for(char c : name) {
		if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
			out += c;
		else
			out += '_';
	}
	if(out.empty())
		out = "screenshot";
	return out;
}

void onFrameRendered() {
	std::vector<std::string> shots;
	{
		threads::Lock lock(shotMutex);
		if(pendingShots.empty())
			return;
		shots.swap(pendingShots);
	}
	if(!devices.render || devices.driver->win_width <= 0 || devices.driver->win_height <= 0)
		return;

	std::string dir = screenshotDir.empty() ? path_join(getProfileRoot(), "screenshots") : screenshotDir;
	makeDirectory(dir);

	int w = devices.driver->win_width, h = devices.driver->win_height;
	Image* screen = devices.render->getScreen(0, 0, w, h);
	for(auto& name : shots) {
		std::string file = path_join(dir, safeFileName(name) + ".png");
		if(saveImage(screen, file.c_str(), true))
			out(format("[TEST] screenshot $1", file));
		else
			out(format("[TEST] could not write screenshot $1", file));
	}
	delete screen;
}

//Script bindings
static void scr_testScreenshot(const std::string& name) {
	threads::Lock lock(shotMutex);
	pendingShots.push_back(name);
}

static void scr_testFocusCamera(Object* obj, double distance) {
	threads::Lock lock(shotMutex);
	if(cameraFocus)
		cameraFocus->drop();
	cameraFocus = obj;
	cameraDistance = distance;
	//The handle parameter holds a reference that we keep
}

static Object* scr_testTakeCameraFocus(double& distance) {
	threads::Lock lock(shotMutex);
	Object* obj = cameraFocus;
	distance = cameraDistance;
	cameraFocus = nullptr;
	//The returned handle takes over our reference
	return obj;
}

static void recordFailure(const std::string& msg) {
	threads::Lock lock(resultMutex);
	TestCase* tc = currentTest();
	if(tc) {
		failTest(*tc, msg);
	}
	else {
		globalFailures.push_back(msg);
		if(active)
			out(format("[TEST] FAIL <outside test>: $1", msg));
		else
			error("testFail: %s", msg.c_str());
	}
}

static std::string scriptLocation() {
	asIScriptContext* ctx = asGetActiveContext();
	if(!ctx)
		return std::string();
	const char* section = nullptr;
	int line = ctx->GetLineNumber(0, nullptr, &section);
	if(!section)
		return std::string();
	std::string sec = section;
	auto pos = sec.find("scripts/");
	if(pos != std::string::npos)
		sec = sec.substr(pos);
	return format(" ($1:$2)", sec, line);
}

static void scr_testCheck(bool condition, const std::string& msg) {
	{
		threads::Lock lock(resultMutex);
		TestCase* tc = currentTest();
		if(tc)
			tc->checks += 1;
		else
			globalChecks += 1;
	}
	if(!condition)
		recordFailure(msg + scriptLocation());
}

static void scr_testFail(const std::string& msg) {
	recordFailure(msg + scriptLocation());
}

static void scr_testLog(const std::string& msg) {
	TestCase* tc = currentTest();
	out(format("[TEST] $1: $2", tc ? tc->name : std::string("log"), msg));
}

static bool scr_isTestRun() {
	return active;
}

static bool scr_isHeadless() {
	return headless;
}

static std::string scr_testFilter() {
	return filter;
}

void RegisterTestBinds() {
	using namespace scripts;
	bind("void testCheck(bool condition, const string& message)", asFUNCTION(scr_testCheck))
		doc("Test assertion. Records a failure for the running test if condition is false.", "", "");
	bind("void testFail(const string& message)", asFUNCTION(scr_testFail))
		doc("Records a failure for the running test.", "");
	bind("void testLog(const string& message)", asFUNCTION(scr_testLog))
		doc("Writes a line to the test output.", "");
	bind("bool get_isTestRun()", asFUNCTION(scr_isTestRun))
		doc("True when the game was started with --test.", "");
	bind("bool get_isHeadless()", asFUNCTION(scr_isHeadless))
		doc("True when the game was started with --headless (window hidden).", "");
	bind("string get_testFilter()", asFUNCTION(scr_testFilter))
		doc("The --test filter.", "");
	bind("void testScreenshot(const string& name)", asFUNCTION(scr_testScreenshot))
		doc("Saves the screen as <name>.png after the next rendered frame.", "");
	bind("void testFocusCamera(Object@ obj, double distance = 0)", asFUNCTION(scr_testFocusCamera))
		doc("Asks the client to move the galaxy camera to obj. distance > 0 also sets the camera distance.", "", "");
	bind("Object@ testTakeCameraFocus(double &out distance)", asFUNCTION(scr_testTakeCameraFocus))
		doc("Returns and clears the request made with testFocusCamera, or null.", "", "");
}

};

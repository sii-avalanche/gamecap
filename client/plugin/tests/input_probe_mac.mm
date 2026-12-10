// macOS: prints what the input capture records for one program, without OBS.
// A quick way to check permissions, key translation, raw mouse motion and
// the cursor lock detection for a particular game.
//
//   dist/input_probe <bundle id or executable name> [seconds]
//
// The program that runs this (Terminal, ...) needs the Input Monitoring
// permission. Built by scripts/build.sh --tests.
#import <ApplicationServices/ApplicationServices.h>

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <time.h>
#include <unistd.h>

#include "../src/mac/input_capture.h"

using namespace gamecap;

static uint64_t now_ns()
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static const char *type_name(uint16_t type)
{
	switch (type) {
	case EV_KEY:
		return "key";
	case EV_MOUSE_MOVE:
		return "move";
	case EV_MOUSE_BUTTON:
		return "button";
	case EV_MOUSE_WHEEL:
		return "wheel";
	case EV_FOCUS:
		return "focus";
	case EV_CURSOR:
		return "cursor";
	case EV_WINDOW:
		return "region";
	default:
		return "?";
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: input_probe <bundle id or executable name> [seconds]\n");
		return 2;
	}
	std::string target = argv[1];
	for (char &c : target)
		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
	const int seconds = argc > 2 ? atoi(argv[2]) : 20;

	if (!CGPreflightListenEventAccess()) {
		CGRequestListenEventAccess();
		fprintf(stderr, "Input Monitoring is not allowed for the program running this probe; keyboard input will "
				"be missing. Allow it in System Settings, then run the probe again.\n");
	}

	const uint64_t start = now_ns();
	InputCapture capture(
		now_ns,
		[start](const Event &e) {
			printf("%9.3f ms  %-6s flags=0x%04x a=%d b=%d\n", (double)(e.t_ns - start) / 1e6, type_name(e.type),
			       (unsigned)e.flags, e.a, e.b);
			fflush(stdout);
		},
		[](const std::string &msg) { fprintf(stderr, "[capture] %s\n", msg.c_str()); });
	capture.set_targets({target});
	if (!capture.start()) {
		fprintf(stderr, "input capture could not start\n");
		return 1;
	}
	fprintf(stderr, "bring '%s' to the front; recording its input for %d s\n", target.c_str(), seconds);
	// Sample the cursor at 60 Hz, the way the plugin does once per frame.
	for (int i = 0; i < seconds * 60; i++) {
		capture.sample_cursor();
		usleep(16667);
	}
	capture.stop();
	return 0;
}

// SPDX-License-Identifier: MIT
#include "keyboard-tactile.h"
#include <LunarTactile/FocusTactile.h>
#include <QCoreApplication>
#include <QSocketNotifier>
#include <cerrno>
#include <cstdio>
#include <sys/socket.h>
#include <unistd.h>

// Match the volume rocker. Each Dry+ kick needs its own reverse phase.
static void tick(FocusTactilePattern *pattern, int at, double strength) {
	pattern->kick(at, strength, 205);
	pattern->intensityAt(at, 0);
	pattern->intensityAt(at + 6, 0);
	pattern->intensityAt(at + 7, 1);
	pattern->intensityAt(at + 16, 1);
	pattern->intensityAt(at + 17, .55);
	pattern->intensityAt(at + 29, .55);
}

int main(int argc, char **argv) {
	QCoreApplication app(argc, argv);
	FocusTactilePlayer players[CUE_COUNT];
	// All single-key clicks share the same strike and brake.
	tick(players[CUE_TAP].pattern(), 0, .32);
	tick(players[CUE_SHIFT].pattern(), 0, .34);
	tick(players[CUE_SHIFT].pattern(), 45, .23);
	tick(players[CUE_DONE].pattern(), 0, 1);
	tick(players[CUE_DONE].pattern(), 80, .4);

	for (auto &player : players) {
		QObject::connect(&player, &FocusTactilePlayer::failed, &app,
			[](int code, const QString &detail) {
				fprintf(stderr, "starry-tactile: %d %s\n", code, qPrintable(detail));
			});
		player.prepare();
	}

	// EOF follows launcher exit. Coalesce queued clicks if the broker stalls.
	QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
	QObject::connect(&input, &QSocketNotifier::activated, &app, [&] {
		unsigned char latest = CUE_COUNT;
		for (;;) {
			unsigned char cue;
			ssize_t n = recv(STDIN_FILENO, &cue, sizeof(cue), MSG_DONTWAIT | MSG_TRUNC);
			if (n < 0 && errno == EINTR) continue;
			if (n < 0 && errno == EAGAIN) break;
			if (n <= 0) {
				app.quit();
				return;
			}
			if (n == 1 && cue < CUE_COUNT) latest = cue;
		}
		if (latest < CUE_COUNT) players[latest].play();
	});
	return app.exec();
}

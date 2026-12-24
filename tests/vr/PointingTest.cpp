/*
 * Copyright 2026 Arx Libertatis VR contributors <kazakov.s.fl@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <cstdlib>
#include <iostream>
#include "vr/VRPointing.h"

namespace {

void check(bool condition, const char * name) {
	if(!condition) {
		std::cerr << "FAIL: " << name << '\n';
		std::exit(1);
	}
}

struct Press {
	int taps = 0;
	int held = 0; // Updates
	int passed = 0;
};

//! Press the button for a time, then release it. Holding has a function until the given time and shows if it can.
Press press(vr::TapOrHoldButton & button, float seconds, int hz, float holdableUntil = 1000.f, bool shows = true) {
	Press result;
	int frames = int(seconds * float(hz));
	for(int frame = 0; frame < frames + 3; frame++) {
		button.update(frame < frames, float(frame) / float(hz) < holdableUntil, 1.f / float(hz));
		result.taps += button.wasTapped();
		result.held += button.isHeld();
		if(button.isHeld() && shows) {
			button.show();
		}
		result.passed += button.isPassedThrough();
	}
	return result;
}

float degreesBetween(const glm::quat & a, const glm::quat & b) {
	return glm::degrees(2.f * std::acos(std::min(std::abs(glm::dot(a, b)), 1.f)));
}

glm::quat yaw(float degrees) {
	return glm::angleAxis(glm::radians(degrees), glm::vec3(0.f, 1.f, 0.f));
}

} // namespace

int main() {
	
	for(int hz : { 72, 90, 120 }) {
		
		vr::TapOrHoldButton button;
		Press tap = press(button, 0.1f, hz);
		check(tap.taps == 1 && tap.held == 0 && tap.passed == 0, "a short press is one tap");
		Press hold = press(button, 1.f, hz);
		check(hold.taps == 0 && hold.passed == 0, "holding is no tap");
		check(std::abs(float(hold.held) / float(hz) - 0.8f) < 0.05f, "held after the hold time until released");
		Press slow = press(button, 0.3f, hz);
		check(slow.taps == 1 && slow.held > 0, "a slow press is a tap too");
		Press hidden = press(button, 1.f, hz, 1000.f, false);
		check(hidden.taps == 1 && hidden.held > 0, "holding is a tap if the second function never showed");
		Press shown = press(button, 1.f, hz);
		check(shown.taps == 0, "no tap again once it shows");
		for(int frame = 0; frame < hz * 3 / 10; frame++) {
			button.update(true, true, 1.f / float(hz));
		}
		button.use();
		button.update(false, true, 1.f / float(hz));
		check(!button.wasTapped(), "no tap after using the second function");
		button.update(true, true, 1.f / float(hz));
		check(button.isUndecided() && !button.isHeld(), "undecided when it is pressed");
		button.hold();
		check(button.isHeld() && !button.isUndecided(), "held at once");
		button.use();
		button.update(false, true, 1.f / float(hz));
		check(!button.wasTapped(), "no tap after holding at once and using it");
		button.hold();
		check(!button.isHeld(), "not held while released");
		button.update(true, false, 1.f / float(hz));
		button.hold();
		check(!button.isHeld() && button.isPassedThrough(), "not held if it passes through");
		button.update(false, true, 1.f / float(hz));
		Press again = press(button, 0.1f, hz);
		check(again.taps == 1 && again.held == 0, "a tap after holding");
		Press passed = press(button, 1.f, hz, 0.f);
		check(passed.taps == 0 && passed.held == 0 && passed.passed == hz, "not holdable: passes through at once");
		Press left = press(button, 1.f, hz, 0.1f);
		check(left.taps == 0 && left.passed == 0 && left.held > 0, "a press keeps the function it started with");
		
		const float dt = 1.f / float(hz);
		
		// A tremor of 0.3 degrees at 9 Hz
		glm::quat steadied = yaw(0.f);
		float largest = 0.f;
		for(int frame = 0; frame < 3 * hz; frame++) {
			float t = float(frame) * dt;
			steadied = vr::steadyAim(steadied, yaw(0.3f * std::sin(t * 9.f * 6.2832f)), dt);
			if(t > 1.f) {
				largest = std::max(largest, degreesBetween(steadied, yaw(0.f)));
			}
		}
		check(largest < 0.15f, "tremor is at least halved");
		
		// Pointing somewhere else, also with the quaternion of the opposite sign
		steadied = yaw(0.f);
		glm::quat target = -yaw(40.f);
		for(int frame = 0; frame < hz / 10; frame++) {
			steadied = vr::steadyAim(steadied, target, dt);
		}
		check(degreesBetween(steadied, target) < 0.75f, "follows a quick turn within 0.1 s");
		
		// Sweeping slowly over the objects
		steadied = yaw(0.f);
		for(int frame = 1; frame <= hz; frame++) {
			steadied = vr::steadyAim(steadied, yaw(float(frame) * dt * 30.f), dt);
		}
		check(degreesBetween(steadied, yaw(30.f)) < 1.5f, "little delay while sweeping");
		
	}
	
	std::cout << "VR pointing tests passed at 72, 90 and 120 Hz\n";
}

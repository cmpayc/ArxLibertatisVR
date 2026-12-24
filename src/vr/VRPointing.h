/*
 * Copyright 2026 Arx Libertatis VR contributors <kazakov.s.fl@gmail.com>
 *
 * This file is part of Arx Libertatis.
 *
 * Arx Libertatis is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Arx Libertatis is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Arx Libertatis.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef ARX_VR_VRPOINTING_H
#define ARX_VR_VRPOINTING_H

#include <algorithm>
#include <cmath>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace vr {

/*!
 * A button with two functions: a tap (reported when it is released) and holding it
 *
 * Without the second function (see update) a press passes through at once, like a button with only one. A press a bit
 * too long for a tap is still one if the second function was not used, so that slow presses are not lost. One of any
 * length is, if the second function never showed (see show): otherwise it would do nothing.
 */
class TapOrHoldButton {
	
public:
	
	static constexpr float HoldTime = 0.2f; //!< s until the second function starts
	static constexpr float TapTime = 0.35f; //!< s, released before this without using the second function it is a tap
	
	//! \param holdable Holding has a function now, only used when the button is pressed
	void update(bool pressed, bool holdable, float dt) {
		m_tapped = false;
		if(!pressed) {
			m_tapped = (m_state == Pressed) || (m_state == Held && !m_used && (!m_shown || m_time < TapTime));
			m_state = Released;
		} else if(m_state == Released) {
			m_state = holdable ? Pressed : PassedThrough;
			m_time = 0.f;
			m_shown = false;
			m_used = false;
		} else {
			m_time += dt;
			if(m_state == Pressed && m_time >= HoldTime) {
				m_state = Held;
			}
		}
	}
	
	//! Start the second function now, if it is not decided yet whether the press is a tap
	void hold() {
		if(m_state == Pressed) {
			m_state = Held;
		}
	}
	
	//! The user can see the second function, it may not be possible yet while the button is held
	void show() { m_shown = true; }
	
	//! The second function was used: releasing the button is no tap
	void use() { m_used = true; }
	
	//! \return true in the update in which a tap ended
	[[nodiscard]] bool wasTapped() const { return m_tapped; }
	
	//! \return true while the press can still become a tap or a hold
	[[nodiscard]] bool isUndecided() const { return m_state == Pressed; }
	
	//! \return true while the button is held for its second function
	[[nodiscard]] bool isHeld() const { return m_state == Held; }
	
	//! \return true while the button is pressed and was not holdable when the press started
	[[nodiscard]] bool isPassedThrough() const { return m_state == PassedThrough; }
	
private:
	
	enum State { Released, Pressed, Held, PassedThrough };
	State m_state = Released;
	float m_time = 0.f;
	bool m_tapped = false;
	bool m_shown = false;
	bool m_used = false;
	
};

/*!
 * Steady the direction a hand points in: the tremor of the hand is a few tenths of a degree, a centimeter or more at
 * the distance of the objects. The further behind the hand it is the faster it follows, so moving the hand does not
 * feel delayed.
 */
inline glm::quat steadyAim(const glm::quat & steadied, const glm::quat & aim, float dt) {
	const float SteadyRate = 8.f; // 1/s
	const float CatchUpRate = 20.f; // 1/s per degree behind
	float cosine = std::min(std::abs(glm::dot(steadied, aim)), 1.f);
	float behind = glm::degrees(2.f * std::acos(cosine));
	return glm::normalize(glm::slerp(steadied, aim, 1.f - std::exp(-dt * (SteadyRate + CatchUpRate * behind))));
}

} // namespace vr

#endif // ARX_VR_VRPOINTING_H

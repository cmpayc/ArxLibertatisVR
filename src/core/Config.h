/*
 * Copyright 2011-2022 Arx Libertatis Team (see the AUTHORS file)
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

#ifndef ARX_CORE_CONFIG_H
#define ARX_CORE_CONFIG_H

#include <string>

#include "audio/AudioTypes.h"

#include "input/InputKey.h"

#include "io/fs/FilePath.h"

#include "math/Types.h"
#include "math/Vector.h"

#include "window/DisplayMode.h"

//! Enum for all the controlling actions
enum ControlAction {
	CONTROLS_CUST_JUMP = 0,
	CONTROLS_CUST_MAGICMODE,
	CONTROLS_CUST_STEALTHMODE,
	CONTROLS_CUST_WALKFORWARD,
	CONTROLS_CUST_WALKBACKWARD,
	CONTROLS_CUST_STRAFELEFT,
	CONTROLS_CUST_STRAFERIGHT,
	CONTROLS_CUST_LEANLEFT,
	CONTROLS_CUST_LEANRIGHT,
	CONTROLS_CUST_CROUCH,
	CONTROLS_CUST_USE,
	CONTROLS_CUST_ACTION,
	CONTROLS_CUST_INVENTORY,
	CONTROLS_CUST_BOOK,
	CONTROLS_CUST_BOOKCHARSHEET,
	CONTROLS_CUST_BOOKSPELL,
	CONTROLS_CUST_BOOKMAP,
	CONTROLS_CUST_BOOKQUEST,
	CONTROLS_CUST_DRINKPOTIONLIFE,
	CONTROLS_CUST_DRINKPOTIONMANA,
	CONTROLS_CUST_DRINKPOTIONCURE,
	CONTROLS_CUST_TORCH,
	CONTROLS_CUST_PRECAST1,
	CONTROLS_CUST_PRECAST2,
	CONTROLS_CUST_PRECAST3,
	CONTROLS_CUST_WEAPON,
	CONTROLS_CUST_QUICKLOAD,
	CONTROLS_CUST_QUICKSAVE,
	CONTROLS_CUST_TURNLEFT,
	CONTROLS_CUST_TURNRIGHT,
	CONTROLS_CUST_LOOKUP,
	CONTROLS_CUST_LOOKDOWN,
	CONTROLS_CUST_STRAFE,
	CONTROLS_CUST_CENTERVIEW,
	CONTROLS_CUST_FREELOOK,
	CONTROLS_CUST_PREVIOUS,
	CONTROLS_CUST_NEXT,
	CONTROLS_CUST_CROUCHTOGGLE,
	CONTROLS_CUST_UNEQUIPWEAPON,
	CONTROLS_CUST_CANCELCURSPELL,
	CONTROLS_CUST_MINIMAP,
	CONTROLS_CUST_TOGGLE_FULLSCREEN,
	CONTROLS_CUST_CONSOLE,
	CONTROLS_CUST_DEBUG,
	NUM_ACTION_KEY
};

enum CinematicWidescreenMode {
	CinematicLetterbox = 0,
	CinematicHardEdges = 1,
	CinematicFadeEdges = 2
};

enum UIScaleFilter {
	UIFilterNearest = 0,
	UIFilterBilinear = 1
};

enum QuickLevelTransition {
	NoQuickLevelTransition = 0,
	JumpToChangeLevel = 1,
	ChangeLevelImmediately = 2,
};

enum AutoReadyWeapon {
	NeverAutoReadyWeapon = 0,
	AutoReadyWeaponNearEnemies = 1,
	AlwaysAutoReadyWeapon = 2,
};

struct ActionKey {
	
	explicit constexpr ActionKey(InputKeyId key_0 = UNUSED,
	                             InputKeyId key_1 = UNUSED)
		: key{ key_0, (key_0 != UNUSED && key_0 == key_1) ? UNUSED : key_1 }
	{ }
	
	InputKeyId key[2];
	static const InputKeyId UNUSED = -1;
};

class Config {
	
public:
	
	// section 'video'
	struct {
		
		std::string renderer;
		
		bool fullscreen;
		DisplayMode mode;
		float gamma;
		
		int vsync;
		int fpsLimit;
		
		float fov;
		bool viewBobbing;
		bool screenShake;
		
		int levelOfDetail;
		float fogDistance;
		bool antialiasing;
		int maxAnisotropicFiltering;
		float renderScale;
		std::string upscaler;
		std::string dlssPreset;
		std::string upscalerPath;
		float fsrSharpness;
		float ambientOcclusion; //!< Strength in [0, 1], 0 = off
		float bloom; //!< Strength in [0, 1], 0 = off
		bool bloomIsDefault; //!< Not set in the config file, the default can still depend on the device (not saved)
		float normalMaps; //!< Strength in [0, 1], 0 = off
		float parallaxMapping; //!< Depth in [0, 1], 0 = off
		float specular; //!< Strength of the highlights on shiny world surfaces in [0, 1], 0 = off
		float reflections; //!< Strength of the screen-space reflections in [0, 1], 0 = off
		int characterSmoothing; //!< Curved character triangles: 0 = off, 1 to 3 = more triangles
		int objectSmoothing; //!< Curved triangles for other models: 0 = off, 1 to 3 = more triangles
		int shadows; //!< Dynamic shadows: 0 = off (blob shadows), 1 to 3 = more lights and sharper shadows
		std::string colorGrading; //!< "off", "natural", "warm" or "cinematic"
		bool pixelLighting;
		bool colorkeyAntialiasing;
		int alphaCutoutAntialiasing;
		
		int bufferSize;
		std::string bufferUpload;
		std::string extensionOverride;
		
	} video;
	
	// section 'interface'
	struct {
		
		std::string language;
		
		bool showCrosshair;
		
		bool limitSpeechWidth;
		CinematicWidescreenMode cinematicWidescreenMode;
		
		float hudScale;
		bool hudScaleInteger;
		float bookScale;
		bool bookScaleInteger;
		float cursorScale;
		bool cursorScaleInteger;
		UIScaleFilter scaleFilter;
		
		float fontSize;
		int fontWeight;
		
		Vec2i thumbnailSize;
		
	} interface;
	
	// section 'window'
	struct {
		
		Vec2i size;
		
		bool minimizeOnFocusLost;
		
	} window;
	
	// section 'audio'
	struct {
		
		std::string language;
		
		std::string backend;
		std::string device;
		
		float volume;
		float sfxVolume;
		float speechVolume;
		float ambianceVolume;
		
		bool eax;
		audio::HRTFAttribute hrtf;
		bool muteOnFocusLost;
		
	} audio;
	
	// section 'input'
	struct {
		
		bool invertMouse;
		AutoReadyWeapon autoReadyWeapon;
		bool mouseLookToggle;
		bool autoDescription;
		int mouseSensitivity;
		int mouseAcceleration;
		bool rawMouseInput;
		bool borderTurning;
		bool useAltRuneRecognition;
		bool improvedBowAim;
		QuickLevelTransition quickLevelTransition;
		bool allowConsole;

	} input;

	// section 'vr'
	struct {

		bool enabled;
		std::string runtime;

		float worldScale;
		//! Raise the view above the eyes of the player model (meters)
		float heightOffset;

		bool snapTurn;
		int snapTurnAngle;
		float smoothTurnSpeed;
		bool handOrientedMovement;
		bool leftHanded;

		float uiDistance;

		//! Eye image size relative to the runtime's recommended size (above 1 for sharper eyes)
		float resolutionScale;

		//! Wrist joint relative to the controller grip pose (meters; x right, y towards the thumb, z backwards)
		Vec3f handOffset;
		
		//! How far the neck of the player model is behind the eyes (meters)
		float bodyOffset;

		//! Smooth the hands of the player model (hides the tremor of the hands)
		bool dampenHands;

		/*!
		 * Play with the keyboard and the mouse like without VR, the headset only looks around: the controllers are not
		 * used, the whole interface is shown in front of the eyes (see isVRMotionControlled)
		 */
		bool keyboardMouse;
		/*!
		 * With keyboardMouse: the headset does not move the view at all, the mouse turns and tilts it like without VR
		 * (see isVRFullMouse)
		 */
		bool fullMouse;

		//! Radius of the player collision cylinder in VR (meters, the game uses 0.52)
		float bodyRadius;
		
		//! Multiplier for the speed of thrown objects
		float throwStrength;
		
		//! Holding the inventory button shows a beam to select objects with (see updateVRPointerMode)
		bool pointerMode;
		
		//! The drawn weapon stays in the hand, otherwise only while the grip is held: letting go puts it away
		bool weaponAutoHold;
		
		//! Show the in-game HUD panel (otherwise only open interfaces are shown)
		bool showHud;
		//! Draw the in-world hand ray for debugging
		bool debugRay;
		//! Show frame rate and frame time statistics at the top of the view (see VRPerf)
		bool showPerf;
		/*!
		 * The desktop window while playing in VR: "fullscreen" (at the video resolution, even if the video settings
		 * say windowed), "window" (at windowResolution) or "off" (a 1280x720 window that is not drawn to). The
		 * interface is drawn at the window's resolution for the headset too: a smaller window makes it cheaper and less
		 * sharp.
		 */
		std::string desktopView;

		//! Size of the desktop window with desktopView "window" (set when the window is created)
		Vec2i windowResolution;

		//! Darken the edges of the view while moving with the stick or turning smoothly: 0 (off) to 3 (strongest)
		int vignette;

		//! MSAA samples of the 3D scene in VR with antialiasing on: 2 or 4 (2 is cheaper on standalone headsets)
		int msaaSamples;

		//! Headset display refresh rate in Hz (0 = system default, requires XR_FB_display_refresh_rate)
		int refreshRate;

		//! Fixed/dynamic foveated rendering level: 0 (off), 1 (low), 2 (medium), 3 (high) (requires XR_FB_foveation)
		int foveation;

		//! Dynamically adjust foveation level based on GPU load when supported by the runtime
		bool foveationDynamic;

		/*!
		 * Sharpening of the eye images by the VR compositor: 0 (off), 1 (normal) or 2 (quality), for eye images smaller
		 * than the display (requires XR_FB_composition_layer_settings)
		 */
		int sharpening;

		/*!
		 * Largest size of a sprite (flames, smoke, halos) relative to the smaller side of the view, 0 for no limit:
		 * next to a fire many large blended sprites are on top of each other, too much for standalone headsets
		 */
		float spriteSizeLimit;

		//! A shield raised towards a melee attacker blocks part of the hit, more with the Defense skill (VRCombat)
		bool shieldBlock;

		//! Living NPCs stop the hands and the held weapons: their bones are physics bodies (VRBody, needs Jolt)
		bool npcContact;

		//! Experimental: runes are drawn on a canvas fixed when the stroke starts, smoothed (VRSystem)
		bool improvedRuneDrawing;

	} vr;
	
	// section 'key'
	ActionKey actions[NUM_ACTION_KEY];
	
	enum MigrationStatus {
		OriginalAssets = 0,
		CaseSensitiveFilenames = 1
	};
	
	// section 'misc'
	struct {
		
		bool forceToggle; // should be in input?

		//! Jolt physics at all (needs ARX_HAVE_JOLT): off, none of the options below is used, the game's own physics only
		bool physics;

		bool ragdolls; //!< Dead NPCs fall as physics ragdolls (needs ARX_HAVE_JOLT)
		
		bool joltItemPhysics; //!< Thrown and dropped items are Jolt rigid bodies, else the standard physics boxes

		bool limbSlicing; //!< Edged weapons slice off body parts that stay as items, else they burst like with blunt ones

		bool limbSlicingAllNpcs; //!< Also NPCs whose scripts turn gore off (SETGORE OFF: all humans but the Ylside)

		bool brutalMode; //!< Killed NPCs fly, cutting limbs off in a kill slows the time with much more blood

		MigrationStatus migration;
		
		int quicksaveSlots;
		
		std::string debug; //!< Logger debug levels.
		
		std::string realtimeOverride;
		
	} misc;
	
	bool setActionKey(ControlAction actionId, size_t index, InputKeyId key);
	void setDefaultActionKeys();
	
	/*!
	 * Saves all config entries to a file.
	 * \return true if the config was saved successfully.
	 */
	bool save();
	
	bool init(const fs::path & file);
	
	void setOutputFile(const fs::path & file);
	
private:
	
	fs::path m_file;
	
};

extern Config config;

#endif // ARX_CORE_CONFIG_H

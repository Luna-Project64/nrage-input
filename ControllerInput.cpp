/*	
	N-Rage`s Dinput8 Plugin
    (C) 2002, 2006  Norbert Wladyka

	Author`s Email: norbert.wladyka@chello.at
	Website: http://go.to/nrage


    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program; if not, write to the free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

#include "commonIncludes.h"
#include <dinput.h>
#include <math.h>
#include <utility>
#include "NRagePluginV2.h"
#include "ControllerInput.h"
#include "Luna.h"

#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#endif

#ifndef max
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif

static_assert( sizeof(TCHAR) == 1, "the device names are ANSI strings" );

GameInput *g_pGameInput = NULL;
ConfigInput *g_pConfigInput = NULL;

// Binding keys: every BUTTON that is bound to a device refers to it by an index into this table
// (BUTTON::iBinding - 1). The table is also the slot list of the GameInput.

static std::vector<BindingKey> g_vBindingKeys;

static bool SameDevice( const DEVICEKEY &a, const DEVICEKEY &b )
{
	if( a.kind != b.kind )
		return false;
	if( a.kind == DeviceKind::Mouse )
		return true;
	//if( !IsEqualGUID( a.guid, GUID_NULL ) || !IsEqualGUID( b.guid, GUID_NULL ))
	//	return IsEqualGUID( a.guid, b.guid ) != 0;
	return a.productName == b.productName && a.bProductCounter == b.bProductCounter;
}

DeviceKind DeviceKindOf( BYTE bBtnType )
{
	switch( bBtnType )
	{
	case DT_KEYBUTTON:
		return DeviceKind::Keyboard;
	case DT_MOUSEBUTTON:
	case DT_MOUSEAXE:
		return DeviceKind::Mouse;
	default:
		return DeviceKind::Pad;
	}
}

int BindDevice( const DEVICEKEY &key, const GUID& guid )
{
	for( size_t i = 0; i < g_vBindingKeys.size(); ++i )
		if( SameDevice( g_vBindingKeys[i].dev, key ))
			return (int)i + 1;

	g_vBindingKeys.push_back( { key, guid } );
	return (int)g_vBindingKeys.size();
}

const struct BindingKey *FindBindingKey( int iBinding )
{
	if( iBinding <= 0 || (size_t)iBinding > g_vBindingKeys.size() )
		return NULL;
	return &g_vBindingKeys[iBinding - 1];
}

template<class F> static void ForEachButton( F f )
{
	for( int i = 0; i < ARRAYSIZE( g_pcControllers ); ++i )
	{
		for( int j = 0; j < ARRAYSIZE( g_pcControllers[i].aButton ); ++j )
			f( g_pcControllers[i].aButton[j] );
		for( int j = 0; j < g_pcControllers[i].nModifiers; ++j )
			f( g_pcControllers[i].pModifiers[j].btnButton );
	}
	for( int i = 0; i < ARRAYSIZE( g_scShortcuts.Player ); ++i )
		for( int j = 0; j < SC_TOTAL; ++j )
			f( g_scShortcuts.Player[i].aButtons[j] );
	f( g_scShortcuts.bMouseLock );
}

static void CompactBindingKeys()
{
	std::vector<BindingKey> vOld;
	vOld.swap( g_vBindingKeys );

	ForEachButton( [&]( BUTTON &btn )
	{
		if( btn.iBinding <= 0 || (size_t)btn.iBinding > vOld.size() )
			btn.iBinding = 0;
		else
			btn.iBinding = BindDevice( vOld[btn.iBinding - 1].dev, vOld[btn.iBinding - 1].guid );
	} );
}

BYTE ToRumbleByte( RumbleType type )
{
	switch( type )
	{
	case RumbleType::Constant:	return RUMBLE_EFF1;
	case RumbleType::Periodic:	return RUMBLE_EFF2;
	case RumbleType::Direct:	return RUMBLE_EFF3;
	default:					return 0;
	}
}

RumbleType ToRumbleType( BYTE bRumbleTyp )
{
	switch( bRumbleTyp )
	{
	case RUMBLE_EFF1:	return RumbleType::Constant;
	case RUMBLE_EFF2:	return RumbleType::Periodic;
	case RUMBLE_EFF3:	return RumbleType::Direct;
	default:			return RumbleType::None;
	}
}

// Counts how many of each type of button assignment (keyboard, mouse, gamepad)
DWORD CountControllerStructDevs( CONTROLLER *pController )
{
	BYTE bMouse = 0, bKeyboard = 0, bGamePad = 0;
	BYTE bDType;

	bool fModifier = ( pController->pModifiers != NULL );
	int i = ( fModifier ) ? pController->nModifiers : ARRAYSIZE( pController->aButton );
	i--;

	for( ; i >= 0 || fModifier; --i )
	{
		if( i < 0 )
		{
			i = ARRAYSIZE( pController->aButton ) - 1;
			fModifier = false;
		}

		bDType = ( fModifier )	? pController->pModifiers[i].btnButton.bBtnType
								: pController->aButton[i].bBtnType;

		switch( bDType )
		{
		case DT_JOYBUTTON:
		case DT_JOYAXE:
		case DT_JOYSLIDER:
		case DT_JOYPOV:
			++bGamePad;
			break;

		case DT_KEYBUTTON:
			++bKeyboard;
			break;

		case DT_MOUSEBUTTON:
		case DT_MOUSEAXE:
			++bMouse;
			break;
		}
	}

	pController->fGamePad	= bGamePad != 0;
	pController->fKeyboard	= bKeyboard != 0;
	pController->fMouse		= bMouse != 0;

	return MAKELONG( MAKEWORD( bGamePad, bMouse ), MAKEWORD( bKeyboard, ( bMouse + bKeyboard + bGamePad )));
}

void RebuildGameInput()
{
	delete g_pGameInput;
	g_pGameInput = NULL;

	CompactBindingKeys();

	bool fMouse = false;
	for( int i = 0; i < ARRAYSIZE( g_pcControllers ); ++i )
		if( g_pcControllers[i].fPlugged )
		{
			CountControllerStructDevs( &g_pcControllers[i] );
			fMouse |= g_pcControllers[i].fMouse != 0;
		}

	// without any mouse binding there is nothing to lock; only a shortcut can lock the mouse again
	if( !fMouse )
		g_bExclusiveMouse = false;

	GAMEINPUTDESC desc = {};
	desc.hMainWindow = g_strEmuInfo.hMainWindow;

	for (const auto& bindingKey : g_vBindingKeys)
	{
		desc.slotKeys.push_back(bindingKey.dev);
	}

	DEVICEKEY mouse = {};	// the mouse is always opened, so that the mouse lock shortcut works without a mouse binding
	//mouse.guid = GUID_SysMouse;
	mouse.kind = DeviceKind::Mouse;
	desc.slotKeys.push_back( mouse );
	desc.fMouseExclusive = g_bExclusiveMouse;
	for( int i = 0; i < 4; ++i )
	{
		desc.rumble[i].guid = g_pcControllers[i].guidFFDevice;
		desc.rumble[i].type = IsEqualGUID( desc.rumble[i].guid, GUID_NULL ) ? RumbleType::None : ToRumbleType( g_pcControllers[i].bRumbleTyp );
		desc.rumble[i].lStrength = g_pcControllers[i].bRumbleStrength * 100;
	}

	g_pGameInput = new GameInput( g_strEmuInfo.hinst, desc );
}

static const DEVICESTATE &StateOf( const BUTTON &btn )
{
	static const DEVICESTATE s_none = {};
	return ( g_pGameInput && btn.iBinding > 0 ) ? g_pGameInput->State( btn.iBinding - 1 ) : s_none;
}

inline bool GetJoyPadPOV( const DWORD *dwDegree, BYTE AxeId )
// TRUE if specified Direction is Pressed
{
	if( LOWORD( *dwDegree ) == 0xFFFF )
		return false;

	bool bPressed;

	switch( AxeId )
	{
	case AI_POV_DOWN:
		bPressed = (( *dwDegree >= 18000 - POVANGLETHRESH ) && (*dwDegree <= 18000 + POVANGLETHRESH ));
		break;
	case AI_POV_LEFT:
		bPressed = (( *dwDegree >= 27000 - POVANGLETHRESH ) && (*dwDegree <= 27000 + POVANGLETHRESH ));
		break;
	case AI_POV_RIGHT:
		bPressed = (( *dwDegree >= 9000 - POVANGLETHRESH ) && (*dwDegree <= 9000 + POVANGLETHRESH ));
		break;
	case AI_POV_UP:
		bPressed = (( *dwDegree >= 36000 - POVANGLETHRESH ) || ( *dwDegree <= 0 + POVANGLETHRESH ));
		break;
	default:
		bPressed = false;
	}
	
	return bPressed;
}

// Fill in button states and axis states for controller indexController, into the struct pdwData.
// pdwData is a pointer to a 4 byte BUTTONS union, if anyone cares
bool GetNControllerInput ( const int indexController, LPDWORD pdwData )
{
	*pdwData = 0;
	WORD w_Buttons = 0;
	// WORD w_Axes = 0;

	LPCONTROLLER pcController = &g_pcControllers[indexController]; // still needs to be here, but not as important --rabid

	bool b_Value;
	LONG l_Value = 0;

	LONG lAxisValueX = ZEROVALUE;
	LONG lAxisValueY = ZEROVALUE;

	// take this info from the N64 controller struct, regardless of input devices
	float d_ModifierX = (float)pcController->bStickRange / 100.0f;
	float d_ModifierY = (float)pcController->bStickRange / 100.0f;

	int i;

	// do N64-Buttons / modifiers
	for (i = 0; i < pcController->nModifiers; i++ )
	{
		BUTTON btnButton = pcController->pModifiers[i].btnButton;

		b_Value = IsBtnPressed( pcController, btnButton );

		bool fChangeMod = false;

		if( pcController->pModifiers[i].bModType == MDT_CONFIG )
		{ // Config-Type
			if( pcController->pModifiers[i].fToggle )
			{
				if( b_Value && !btnButton.fPrevPressed)
				{
					pcController->pModifiers[i].fStatus = !pcController->pModifiers[i].fStatus;
					fChangeMod = true;
				}
			}
			else
			{
				if(	b_Value != (bool)(btnButton.fPrevPressed))
					fChangeMod = true;
			}
		}
		else if (pcController->pModifiers[i].bModType == MDT_LUNA)
		{
			if (b_Value != (bool)(btnButton.fPrevPressed))
				fChangeMod = true;
		}
		else
		{ // Move / Macro Type
			if( pcController->pModifiers[i].fToggle )
			{
				if( b_Value && !btnButton.fPrevPressed )
					pcController->pModifiers[i].fStatus = !pcController->pModifiers[i].fStatus;
				fChangeMod = ( pcController->pModifiers[i].fStatus != 0 );
			}
			else
			{
				fChangeMod = b_Value;
			}
		}

		if( fChangeMod )
		{
			switch( pcController->pModifiers[i].bModType )
			{
			case MDT_MOVE:
			{
				LPMODSPEC_MOVE args = (LPMODSPEC_MOVE)&pcController->pModifiers[i].dwSpecific;
				d_ModifierX *= args->XModification / 100.0f;
				d_ModifierY *= args->YModification / 100.0f;	
			}
				break;
			case MDT_MACRO:
			{
				LPMODSPEC_MACRO args = (LPMODSPEC_MACRO)&pcController->pModifiers[i].dwSpecific;

				if (args->fRapidFire) // w00t! Rapid Fire here
				{
					if ((unsigned) b_Value != btnButton.fPrevPressed) // New macro pressed
					{
						args->fPrevFireState = 0;
						args->fPrevFireState2 = 0;
					}
					if(!args->fPrevFireState) // This round, a firing is needed
					{
						w_Buttons |= args->aButtons;
						if( args->fAnalogRight )
							lAxisValueX += MAXAXISVALUE;
						else if( args->fAnalogLeft )
							lAxisValueX -= MAXAXISVALUE;

						if( args->fAnalogDown )
							lAxisValueY -= MAXAXISVALUE;
						else if( args->fAnalogUp ) // up
								lAxisValueY += MAXAXISVALUE;
					}

					// Ok, update the firing counters here
					if (args->fRapidFireRate) // Do the rapid fire slowly
					{ // Note that this updates State2 before State... Makes a nice slower square-wave type pulse for the update
						args->fPrevFireState2 = (args->fPrevFireState2 + 1) & 1;
						if (!args->fPrevFireState2)
						{
							args->fPrevFireState = (args->fPrevFireState + 1) & 1;
							DebugWriteA("Slow Rapid Fire - Mark 2\n");
						}
					}
					else // Do a fast rapid fire
					{
						args->fPrevFireState = (args->fPrevFireState + 1) & 1;
						DebugWriteA("Fast Rapid Fire\n");
					}
				}
				else
				{
					w_Buttons |= args->aButtons; // Note this: It lets you push buttons as well as the macro buttons
					if( args->fAnalogRight )
						lAxisValueX += MAXAXISVALUE;
					else if( args->fAnalogLeft )
						lAxisValueX -= MAXAXISVALUE;

					if( args->fAnalogDown )
						lAxisValueY -= MAXAXISVALUE;
					else if( args->fAnalogUp ) // up
						lAxisValueY += MAXAXISVALUE;

					args->fPrevFireState = 0;
				}
			}
				break;
			case MDT_CONFIG:
			{
				LPMODSPEC_CONFIG args = (LPMODSPEC_CONFIG)&pcController->pModifiers[i].dwSpecific;

				if( args->fChangeAnalogConfig )
				{
					BYTE bConfig = (BYTE)args->fAnalogStickMode;
					if( bConfig < PF_AXESETS )
						pcController->bAxisSet = bConfig;
					else
					{
						if( pcController->bAxisSet == PF_AXESETS-1 )
							pcController->bAxisSet = 0;
						else
							++pcController->bAxisSet;
					}

				}
				if( args->fChangeMouseXAxis )
					if (pcController->bMouseMoveX == MM_BUFF)
						pcController->bMouseMoveX = MM_ABS;
					else if (pcController->bMouseMoveX == MM_ABS)
						pcController->bMouseMoveX = MM_BUFF;
				if( args->fChangeMouseYAxis )
					if (pcController->bMouseMoveY == MM_BUFF)
						pcController->bMouseMoveY = MM_ABS;
					else if (pcController->bMouseMoveY == MM_ABS)
						pcController->bMouseMoveY = MM_BUFF;

				if( args->fChangeKeyboardXAxis )
					pcController->fKeyAbsoluteX = !pcController->fKeyAbsoluteX;
				if( args->fChangeKeyboardYAxis )
					pcController->fKeyAbsoluteY = !pcController->fKeyAbsoluteY;
			}
				break;

			case MDT_LUNA:
			{
				int arg = pcController->pModifiers[i].dwSpecific;
				if (Luna::gExCommandHandler)
				{
					switch (arg)
					{
					case LUNAEX_LOAD_STATE:
						if (b_Value)
							Luna::gExCommandHandler(Luna::gMainWindow, LUNA_EXCMD_LOAD_STATE);
						break;
					case LUNAEX_SAVE_STATE:
						if (b_Value)
							Luna::gExCommandHandler(Luna::gMainWindow, LUNA_EXCMD_SAVE_STATE);
						break;
					case LUNAEX_TOGGLE_FPS:
						if (b_Value)
							Luna::gExCommandHandler(Luna::gMainWindow, LUNA_EXCMD_UNLOCK_FPS);
						else
							Luna::gExCommandHandler(Luna::gMainWindow, LUNA_EXCMD_LOCK_FPS);

						break;
					}
				}
				break;
			}
			}
		}

		btnButton.fPrevPressed = b_Value;
		pcController->pModifiers[i].btnButton = btnButton;
	} // END N64 MODIFIERS for

	// do N64-Buttons / modifiers
	for( i = 0; i < PF_APADR; i++ )
	{
		BUTTON btnButton = pcController->aButton[i];

		b_Value = IsBtnPressed( pcController, btnButton );

		w_Buttons |= (((WORD)b_Value) << i);
	} // END N64 BUTTONS for

	long lDeadZoneValue = pcController->bPadDeadZone * RANGERELATIVE / 100;
	float fDeadZoneRelation	= (float)RANGERELATIVE  / (float)( RANGERELATIVE - lDeadZoneValue );

	// do N64 joystick axes
	for ( i = 0; i < 4; i++ )
	{
		//	0 : right
		//	1 : left
		//	2 : down
		//	3 : up

		bool fNegInput = (( i == 1 ) || ( i == 2 )); // Input has to be negated

		BUTTON btnButton = pcController->aButton[PF_APADR + pcController->bAxisSet * 4 + i];

		if( btnButton.iBinding <= 0 )
			continue;

		const DEVICESTATE &state = StateOf( btnButton );
		const LONG *plRawState = (const LONG *)&state.joy;
		
		switch( btnButton.bBtnType )
		{
		case DT_JOYBUTTON:
			l_Value = MAXAXISVALUE;
			b_Value = ( state.joy.rgbButtons[btnButton.bOffset] & 0x80 ) != 0;
			break;

		case DT_JOYSLIDER:
		case DT_JOYAXE:
			l_Value = plRawState[btnButton.bOffset] - ZEROVALUE;

			if( btnButton.bAxisID ) // negative Range
			{
				fNegInput = !fNegInput;

				b_Value = ( l_Value <= -lDeadZoneValue );
				if( b_Value )
					l_Value = (long) ((float)(l_Value + lDeadZoneValue ) * fDeadZoneRelation );
			}
			else
			{
				b_Value = ( l_Value >= lDeadZoneValue );
				if( b_Value )
					l_Value = (long) ((float)(l_Value - lDeadZoneValue ) * fDeadZoneRelation );
			}	
			break;

		case DT_JOYPOV:
			l_Value = MAXAXISVALUE;
			b_Value = GetJoyPadPOV( (const DWORD *)&plRawState[btnButton.bOffset] , btnButton.bAxisID );
			break;

		case DT_KEYBUTTON:
			// deleted a bunch of stuff hereish, won't even pretend to understand how it worked ~N3
			if( state.keys[btnButton.bOffset] & 0x80 )
			{
				b_Value = true;

				l_Value = MAXAXISVALUE;
			}
			else
			{
				b_Value = false;
			}
			break;

		case DT_MOUSEBUTTON:
			l_Value = MAXAXISVALUE;
			b_Value = ( state.mouse.rgbButtons[btnButton.bOffset] & 0x80 ) != 0;
			break;

		case DT_MOUSEAXE:
			if( i < 2 )
				pcController->wAxeBuffer[i] += plRawState[btnButton.bOffset] * pcController->wMouseSensitivityX * MOUSESCALEVALUE;
			else
				pcController->wAxeBuffer[i] += plRawState[btnButton.bOffset] * pcController->wMouseSensitivityY * MOUSESCALEVALUE;

			l_Value = pcController->wAxeBuffer[i];

			// wAxeBuffer is positive for axes 0 and 3 if buffer remains, else zero
			// wAxeBuffer is negative for axes 1 and 2 if buffer remains, else zero

			if(( pcController->bMouseMoveX == MM_ABS && i < 2 ) || ( pcController->bMouseMoveY == MM_ABS &&  i > 1 ))
				pcController->wAxeBuffer[i] = min( max( N64MINAXIS, pcController->wAxeBuffer[i]) , MAXAXISVALUE);
			else if (( pcController->bMouseMoveX == MM_BUFF && i < 2 ) || ( pcController->bMouseMoveY == MM_BUFF &&  i > 1 ))
				pcController->wAxeBuffer[i] = pcController->wAxeBuffer[i] * MOUSEBUFFERDECAY / 100;
			else // "deadpan" mouse
			{
				pcController->wAxeBuffer[i] = 0;
			}

			if( btnButton.bAxisID == AI_AXE_N) // the mouse axis has the '-' flag set
			{
				fNegInput = !fNegInput;

				b_Value = ( l_Value < ZEROVALUE );
			}
			else
			{
				b_Value = ( l_Value > ZEROVALUE );
			}

			break;
		
		case DT_UNASSIGNED:
		default:
			b_Value = false;
		}

		if ( b_Value )
		{
			if ( fNegInput )
				l_Value = -l_Value;
			
			if( i < 2 )
				lAxisValueX += l_Value;
			else
				lAxisValueY += l_Value;
		}
	}

	if( pcController->fKeyboard )
	{
		if( pcController->fKeyAbsoluteX )
		{
			if( pcController->wAxeBuffer[0] > pcController->wAxeBuffer[1] )
			{
				pcController->wAxeBuffer[0] -= pcController->wAxeBuffer[1];
				pcController->wAxeBuffer[1] = 0;
			}
			else
			{
				pcController->wAxeBuffer[1] -= pcController->wAxeBuffer[0];
				pcController->wAxeBuffer[0] = 0;
			}
		}
		if( pcController->fKeyAbsoluteY )
		{
			if( pcController->wAxeBuffer[2] > pcController->wAxeBuffer[3] )
			{
				pcController->wAxeBuffer[2] -= pcController->wAxeBuffer[3];
				pcController->wAxeBuffer[3] = 0;
			}
			else
			{
				pcController->wAxeBuffer[3] -= pcController->wAxeBuffer[2];
				pcController->wAxeBuffer[2] = 0;
			}
		}
	}


	if (pcController->bRapidFireEnabled) {
		if (pcController->bRapidFireCounter >= pcController->bRapidFireRate) {
			w_Buttons = (w_Buttons & 0xFF1F);
			pcController->bRapidFireCounter = 0;
		} else{
			pcController->bRapidFireCounter = pcController->bRapidFireCounter + 1;
		}
	}

	if( pcController->bDiagStretch && ( lAxisValueX || lAxisValueY ))
	{
		float X = fabs(lAxisValueX / 32768.f);
		float Y = fabs(lAxisValueY / 32768.f);
		if (Y > X)
			std::swap(X, Y);

		auto slope = [](float d) { return (1 - d) / d; };
        auto unslope = [](float s) { return 1 / (1 + s); };

		float toSlope = slope(70.f / 85.f);
		float fromSlope = slope(70.f / 85.f - pcController->bDiagStretch / 500.f);

		float fromAvg = X + fromSlope * Y;
		float toAvg = X + toSlope * Y;

		float fullMultiplier = fromAvg / toAvg;
		float addition = fullMultiplier - 1;
		float dampening = fromAvg;

		float multiplier = 1.f + addition * dampening;
		float maxMultiplier = 1.f / max(X, Y);
		if (multiplier > maxMultiplier)
			multiplier = maxMultiplier;

		*pdwData = MAKELONG(w_Buttons,
							MAKEWORD(	(BYTE)(min( max( N64MINAXIS, (long)(lAxisValueX * d_ModifierX * multiplier)), MAXAXISVALUE) / N64DIVIDER ),
										(BYTE)(min( max( N64MINAXIS, (long)(lAxisValueY * d_ModifierY * multiplier)), MAXAXISVALUE) / N64DIVIDER )));
	}
	else
	{
		*pdwData = MAKELONG(w_Buttons,
							MAKEWORD(	(BYTE)(min( max( N64MINAXIS, (long)(lAxisValueX * d_ModifierX )), MAXAXISVALUE) / N64DIVIDER ),
										(BYTE)(min( max( N64MINAXIS, (long)(lAxisValueY * d_ModifierY )), MAXAXISVALUE) / N64DIVIDER )));
	}

	return true;
}

// treat btnButton as a b_Value, and return whether it is pressed or not
bool IsBtnPressed(LPCONTROLLER pcController, BUTTON btnButton)
{
	if( btnButton.iBinding <= 0 )
		return false;

	long l_Value;
	const DEVICESTATE &state = StateOf( btnButton );
	const LONG *plRawState = (const LONG *)&state.joy;

	long AbsThreshold;
	if (pcController) {
		AbsThreshold = (MAXAXISVALUE * pcController->bPadThreshold / 100);
	}
	else {
		AbsThreshold = (RANGERELATIVE * 90 / 100);
	}

	switch ( btnButton.bBtnType )
	{
	case DT_JOYBUTTON:
		return ( state.joy.rgbButtons[btnButton.bOffset] & 0x80 ) != 0;

	case DT_JOYSLIDER:
	case DT_JOYAXE:
		l_Value = plRawState[btnButton.bOffset] - ZEROVALUE;

		if ( btnButton.bAxisID )
			return ( l_Value <= -AbsThreshold );
		else
			return ( l_Value >= AbsThreshold );

	case DT_JOYPOV:
		return GetJoyPadPOV( (const DWORD *)&plRawState[btnButton.bOffset] , btnButton.bAxisID );

	case DT_KEYBUTTON:
		return ( state.keys[btnButton.bOffset] & 0x80 ) != 0;

	case DT_MOUSEBUTTON:
		return ( state.mouse.rgbButtons[btnButton.bOffset] & 0x80 ) != 0;

	case DT_MOUSEAXE:
		l_Value = MOUSEMOVE; // a.k.a. lvalue is button threshold

		if( btnButton.bAxisID )
			return ( plRawState[btnButton.bOffset] < -l_Value );
		else
			return ( plRawState[btnButton.bOffset] > l_Value );
		break;

	case DT_UNASSIGNED:
	default:
		return false;
	}
}


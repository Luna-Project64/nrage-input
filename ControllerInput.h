#ifndef _CONTROLLERINPUT_H_
#define _CONTROLLERINPUT_H_

#include "DirectInput.h"
#include "NRagePluginV2.h"

extern GameInput *g_pGameInput;
extern ConfigInput *g_pConfigInput;

struct BindingKey
{
	DEVICEKEY dev;
	GUID guid;
};

int BindDevice( const DEVICEKEY &key, const GUID& guid );
const BindingKey *FindBindingKey( int iBinding );
DeviceKind DeviceKindOf( BYTE bBtnType );

void RebuildGameInput();

bool GetNControllerInput( const int indexController, LPDWORD pdwData );
bool IsBtnPressed( LPCONTROLLER pcController, BUTTON btnButton );
DWORD CountControllerStructDevs( LPCONTROLLER pController );

#define RUMBLE_EFF1		0x01	// constant force
#define RUMBLE_EFF2		0x02	// periodic (sine)
#define RUMBLE_EFF3		0x80	// Adaptoid direct rumble
BYTE ToRumbleByte( RumbleType type );
RumbleType ToRumbleType( BYTE bRumbleTyp );

#define ZEROVALUE		0
#define RANGERELATIVE	(MAXAXISVALUE - ZEROVALUE + 1)
#define N64MINAXIS		(-32768L)	// the N64 stick can be pushed one step further than the device range
		// plus or minus this many 1/100 degrees counts as GetJoyPadPOV being pressed
#define POVANGLETHRESH	5675

#define MOUSEMOVE			5
#define MOUSESCALEVALUE		10
#define MOUSEBUFFERDECAY	80

#define N64DIVIDER		258

#define STRING_ADAPTOID			"Adaptoid"
#define STRING_GUID_SYSMOUSE	"SysMouse"

#endif

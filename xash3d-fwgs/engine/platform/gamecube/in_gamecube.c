/*
in_gamecube.c - Nintendo GameCube controller (PAD) driver and console mappings
Copyright (C) 2026 Xash3D FWGS contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "platform/platform.h"
#if XASH_INPUT == INPUT_GAMECUBE

#include "input.h"
#include "keydefs.h"
#include "client.h"
#include "platform_gamecube.h"

#include <gccore.h>
#include <ogc/pad.h>
#include <math.h>
#include <string.h>

#define GC_STICK_DEADZONE    0.15f
#define GC_MENU_STICK        48     // raw stick units (about +-100 full tilt) that count as a D-pad press in menus
#define GC_TRIGGER_THRESHOLD 100
#define GC_REPEAT_DELAY      0.40
#define GC_REPEAT_INTERVAL   0.09
#define GC_REPEAT_BUTTONS    ( PAD_BUTTON_UP | PAD_BUTTON_DOWN | PAD_BUTTON_LEFT | PAD_BUTTON_RIGHT )

#define GC_ACT_ATTACK        BIT( 0 )
#define GC_ACT_ATTACK2       BIT( 1 )
#define GC_ACT_JUMP          BIT( 2 )
#define GC_ACT_DUCK          BIT( 3 )
#define GC_ACT_RELOAD        BIT( 4 )
#define GC_ACT_USE           BIT( 5 )

static CVAR_DEFINE_AUTO( gc_yaw_speed, "170", FCVAR_ARCHIVE, "GameCube C-stick horizontal look speed (deg/s)" );
static CVAR_DEFINE_AUTO( gc_pitch_speed, "130", FCVAR_ARCHIVE, "GameCube C-stick vertical look speed (deg/s)" );

static struct
{
	qboolean inited;
	u16      prev_buttons;
	u8       prev_rtrig;
	u8       prev_ltrig;
	uint32_t game_actions;
	s8       stick_x;
	s8       stick_y;
	s8       substick_x;
	s8       substick_y;
	qboolean pad_connected;
	double   repeat_time;
	qboolean vibrating;
	double   vibrate_until;
} gc_pad;

static const struct
{
	u16         mask;
	uint32_t    action;
	const char *cmd_down;
	const char *cmd_up;
} gc_hold_actions[] = {
	{ PAD_BUTTON_A, GC_ACT_JUMP,   "+jump\n",   "-jump\n"   },
	{ PAD_BUTTON_B, GC_ACT_DUCK,   "+duck\n",   "-duck\n"   },
	{ PAD_BUTTON_X, GC_ACT_RELOAD, "+reload\n", "-reload\n" },
	{ PAD_BUTTON_Y, GC_ACT_USE,    "+use\n",    "-use\n"    },
};

static const struct
{
	u16 mask;
	int key;
} gc_menu_keys[] = {
	{ PAD_BUTTON_UP,    K_UPARROW    },
	{ PAD_BUTTON_DOWN,  K_DOWNARROW  },
	{ PAD_BUTTON_LEFT,  K_LEFTARROW  },
	{ PAD_BUTTON_RIGHT, K_RIGHTARROW },
	{ PAD_BUTTON_A,     K_ENTER      },
	{ PAD_BUTTON_B,     K_ESCAPE     },
};

static void GC_ReleaseGameActions( void )
{
	if( gc_pad.game_actions & GC_ACT_ATTACK )
		Cbuf_AddText( "-attack\n" );
	if( gc_pad.game_actions & GC_ACT_ATTACK2 )
		Cbuf_AddText( "-attack2\n" );

	for( size_t i = 0; i < ARRAYSIZE( gc_hold_actions ); i++ )
	{
		if( gc_pad.game_actions & gc_hold_actions[i].action )
			Cbuf_AddText( gc_hold_actions[i].cmd_up );
	}

	gc_pad.game_actions = 0;
}

static void GC_SetActionState( uint32_t bit, qboolean down, const char *cmd_down, const char *cmd_up )
{
	qboolean was_down = ( gc_pad.game_actions & bit ) != 0;

	if( down == was_down )
		return;

	if( down )
	{
		gc_pad.game_actions |= bit;
		Cbuf_AddText( cmd_down );
	}
	else
	{
		gc_pad.game_actions &= ~bit;
		Cbuf_AddText( cmd_up );
	}
}

static void GC_ApplyRadialDeadzone( float raw_x, float raw_y, float *out_x, float *out_y )
{
	float mag = sqrtf( raw_x * raw_x + raw_y * raw_y );

	if( mag <= GC_STICK_DEADZONE )
	{
		*out_x = 0.0f;
		*out_y = 0.0f;
		return;
	}

	float clamped = ( mag > 1.0f ) ? 1.0f : mag;
	float scaled = ( clamped - GC_STICK_DEADZONE ) / ( 1.0f - GC_STICK_DEADZONE );
	float scale = scaled / mag;

	*out_x = raw_x * scale;
	*out_y = raw_y * scale;
}

void GC_Input_Init( void )
{
	if( gc_pad.inited )
		return;

	memset( &gc_pad, 0, sizeof( gc_pad ));
	PAD_Init();
	gc_pad.inited = true;

	Cvar_RegisterVariable( &gc_yaw_speed );
	Cvar_RegisterVariable( &gc_pitch_speed );
}

void GC_Input_Shutdown( void )
{
	if( gc_pad.vibrating )
	{
		PAD_ControlMotor( 0, PAD_MOTOR_STOP );
		gc_pad.vibrating = false;
	}
}

void Platform_RunEvents( void )
{
	u16 held, changed;
	u8 r_down, l_down;
	qboolean in_game;

	if( !gc_pad.inited )
		return;

	if( gc_pad.vibrating && host.realtime >= gc_pad.vibrate_until )
	{
		PAD_ControlMotor( 0, PAD_MOTOR_STOP );
		gc_pad.vibrating = false;
	}

	PAD_ScanPads();

	held = PAD_ButtonsHeld( 0 );
	gc_pad.stick_x    = PAD_StickX( 0 );
	gc_pad.stick_y    = PAD_StickY( 0 );
	gc_pad.substick_x = PAD_SubStickX( 0 );
	gc_pad.substick_y = PAD_SubStickY( 0 );
	gc_pad.pad_connected = true;

	r_down = ( PAD_TriggerR( 0 ) > GC_TRIGGER_THRESHOLD ) || ( held & PAD_TRIGGER_R );
	l_down = ( PAD_TriggerL( 0 ) > GC_TRIGGER_THRESHOLD ) || ( held & PAD_TRIGGER_L );

	in_game = ( cls.key_dest == key_game );

	// Menus/console: the left stick doubles as the D-pad (same press/repeat path)
	if( !in_game )
	{
		if( gc_pad.stick_y >  GC_MENU_STICK ) held |= PAD_BUTTON_UP;
		if( gc_pad.stick_y < -GC_MENU_STICK ) held |= PAD_BUTTON_DOWN;
		if( gc_pad.stick_x < -GC_MENU_STICK ) held |= PAD_BUTTON_LEFT;
		if( gc_pad.stick_x >  GC_MENU_STICK ) held |= PAD_BUTTON_RIGHT;
	}

	changed = held ^ gc_pad.prev_buttons;

	// Start button toggles menu / escape everywhere
	if( changed & PAD_BUTTON_START )
		Key_Event( K_ESCAPE, ( held & PAD_BUTTON_START ) != 0 );

	if( !in_game )
	{
		GC_ReleaseGameActions();

		for( size_t i = 0; i < ARRAYSIZE( gc_menu_keys ); i++ )
		{
			if( changed & gc_menu_keys[i].mask )
				Key_Event( gc_menu_keys[i].key, ( held & gc_menu_keys[i].mask ) != 0 );
		}

		if( changed & GC_REPEAT_BUTTONS )
			gc_pad.repeat_time = ( held & GC_REPEAT_BUTTONS ) ? ( host.realtime + GC_REPEAT_DELAY ) : 0.0;

		if( gc_pad.repeat_time > 0.0 && host.realtime >= gc_pad.repeat_time )
		{
			for( size_t i = 0; i < ARRAYSIZE( gc_menu_keys ); i++ )
			{
				if(( gc_menu_keys[i].mask & GC_REPEAT_BUTTONS ) && ( held & gc_menu_keys[i].mask ))
					Key_Event( gc_menu_keys[i].key, true );
			}
			gc_pad.repeat_time = host.realtime + GC_REPEAT_INTERVAL;
		}
	}
	else
	{
		// Triggers: R -> +attack, L -> +attack2
		GC_SetActionState( GC_ACT_ATTACK, r_down != 0, "+attack\n", "-attack\n" );
		GC_SetActionState( GC_ACT_ATTACK2, l_down != 0, "+attack2\n", "-attack2\n" );

		// Face buttons: A -> +jump, B -> +duck, X -> +reload, Y -> +use
		for( size_t i = 0; i < ARRAYSIZE( gc_hold_actions ); i++ )
		{
			qboolean btn_down = ( held & gc_hold_actions[i].mask ) != 0;
			GC_SetActionState( gc_hold_actions[i].action, btn_down,
				gc_hold_actions[i].cmd_down, gc_hold_actions[i].cmd_up );
		}

		// Z -> flashlight toggle (impulse 100)
		if(( changed & PAD_TRIGGER_Z ) && ( held & PAD_TRIGGER_Z ))
			Cbuf_AddText( "impulse 100\n" );

		// D-Pad Up / Down -> inventory next / prev
		if(( changed & PAD_BUTTON_UP ) && ( held & PAD_BUTTON_UP ))
			Cbuf_AddText( "invnext\n" );
		if(( changed & PAD_BUTTON_DOWN ) && ( held & PAD_BUTTON_DOWN ))
			Cbuf_AddText( "invprev\n" );

		// D-Pad Left / Right -> quicksave / quickload
		if(( changed & PAD_BUTTON_LEFT ) && ( held & PAD_BUTTON_LEFT ))
			Cbuf_AddText( "save quick\n" );
		if(( changed & PAD_BUTTON_RIGHT ) && ( held & PAD_BUTTON_RIGHT ))
			Cbuf_AddText( "load quick\n" );

		gc_pad.repeat_time = 0.0;
	}

	gc_pad.prev_buttons = held;
	gc_pad.prev_rtrig = r_down;
	gc_pad.prev_ltrig = l_down;
}

void GameCube_CollectInput( float *forward, float *side, float *pitch, float *yaw )
{
	float lx, ly, rx, ry;
	float quad_x, quad_y;

	if( !gc_pad.inited || !gc_pad.pad_connected )
		return;

	// Left stick: 15% radial deadzone -> forward/strafe
	GC_ApplyRadialDeadzone(
		bound( -1.0f, (float)gc_pad.stick_x / 127.0f, 1.0f ),
		bound( -1.0f, (float)gc_pad.stick_y / 127.0f, 1.0f ),
		&lx, &ly );

	*side    += lx;
	*forward += ly;

	// C-stick: 15% radial deadzone + quadratic response curve (val * |val|)
	GC_ApplyRadialDeadzone(
		bound( -1.0f, (float)gc_pad.substick_x / 127.0f, 1.0f ),
		bound( -1.0f, (float)gc_pad.substick_y / 127.0f, 1.0f ),
		&rx, &ry );

	quad_x = rx * fabsf( rx );
	quad_y = ry * fabsf( ry );

	// Positive X turns right (-yaw in Quake angles); positive Y looks up (-pitch)
	*yaw   -= quad_x * gc_yaw_speed.value * host.realframetime;
	*pitch -= quad_y * gc_pitch_speed.value * host.realframetime;
}

void Platform_MouseMove( float *x, float *y )
{
	if( x ) *x = 0.0f;
	if( y ) *y = 0.0f;
}

void Platform_Vibrate2( float time, int low_freq, int high_freq, uint flags )
{
	(void)low_freq;
	(void)high_freq;
	(void)flags;

	if( !gc_pad.inited || time <= 0.0f )
		return;

	PAD_ControlMotor( 0, PAD_MOTOR_RUMBLE );
	gc_pad.vibrating = true;
	gc_pad.vibrate_until = host.realtime + time / 1000.0f;
}

void Platform_Vibrate( float time, char flags )
{
	Platform_Vibrate2( time, -1, -1, (uint)flags );
}

#endif // XASH_INPUT == INPUT_GAMECUBE

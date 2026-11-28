/*
*
*    This program is free software; you can redistribute it and/or modify it
*    under the terms of the GNU General Public License as published by the
*    Free Software Foundation; either version 2 of the License, or (at
*    your option) any later version.
*
*    This program is distributed in the hope that it will be useful, but
*    WITHOUT ANY WARRANTY; without even the implied warranty of
*    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
*    General Public License for more details.
*
*    You should have received a copy of the GNU General Public License
*    along with this program; if not, write to the Free Software Foundation,
*    Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*
*    In addition, as a special exception, the author gives permission to
*    link the code of this program with the Half-Life Game Engine ("HL
*    Engine") and Modified Game Libraries ("MODs") developed by Valve,
*    L.L.C ("Valve").  You must obey the GNU General Public License in all
*    respects for all of the code used other than the HL Engine and MODs
*    from Valve.  If you modify this file, you may extend this exception
*    to your version of the file, but you are not obligated to do so.  If
*    you do not wish to do so, delete this exception statement from your
*    version.
*
*/
#include "events.h"
#include "wpn_shared.h"


static const char *SOUNDS_NAME = "weapons/knife_miss1.wav";

void EV_Knife( struct event_args_s *args )
{
	int    idx = args->entindex;
	Vector origin( args->origin );

	if( EV_IsLocal( idx ))
	{
		gEngfuncs.pEventAPI->EV_WeaponAnimation( args->iparam1, 2 );
		LH_CSVR_WeaponId weap = LH_CSVR_WEAP_KNIFE_SWING;
		if( args->iparam1 == KNIFE_STABHIT )
			weap = LH_CSVR_WEAP_KNIFE_STAB;
		else if( args->iparam1 == KNIFE_MIDATTACK1HIT || args->iparam1 == KNIFE_MIDATTACK2HIT || args->iparam1 == KNIFE_SHIELD_ATTACKHIT )
			weap = LH_CSVR_WEAP_KNIFE_SLASH;
		LH_CSVR_OnWeaponFire( weap, false, LH_CSVR_ELITES_AUTO );
	}

	//Play Swing sound
	PLAY_EVENT_SOUND( SOUNDS_NAME );
}

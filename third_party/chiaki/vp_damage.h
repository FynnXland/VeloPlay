// SPDX-License-Identifier: AGPL-3.0-only
//
// Which pictures of the stream are damaged. When a picture is lost for good,
// the library rewrites the next one so that it refers to an older picture the
// decoder has. It decodes, but looks wrong wherever something moved, and so
// does every picture that refers to it in turn. The library marks only the
// first of them; this follows the rest. Kept apart from vp_session.c so a
// test can run it.

#ifndef VP_DAMAGE_H
#define VP_DAMAGE_H

#include <stdbool.h>
#include <stdint.h>

#define VP_DAMAGE_KEPT 16 /* as many pictures as the library keeps for reference */

typedef struct VpDamage
{
	uint16_t frames[VP_DAMAGE_KEPT]; /* numbers of damaged pictures */
	bool used[VP_DAMAGE_KEPT];
	unsigned next;
	uint16_t newest; /* the last one damaged */
	bool any;
} VpDamage;

/* False while nothing damaged can still be referred to: the caller then does
 * not even have to look what a picture refers to. */
static inline bool vp_damage_pending(const VpDamage *damage, uint16_t frame)
{
	return damage->any && (uint16_t)(frame - damage->newest) <= VP_DAMAGE_KEPT;
}

/* Notes picture `frame` and says whether it is damaged. `refers_to` is the
 * picture it is built on; `whole` means it is built on none. */
static inline bool vp_damage_note(VpDamage *damage, uint16_t frame, bool whole, uint16_t refers_to, bool rewritten)
{
	bool damaged = rewritten;
	if(!damaged && !whole && vp_damage_pending(damage, frame))
	{
		for(unsigned i = 0; i < VP_DAMAGE_KEPT; i++)
		{
			if(damage->used[i] && damage->frames[i] == refers_to)
			{
				damaged = true;
				break;
			}
		}
	}
	if(whole)
	{
		/* Nothing before a whole picture matters any more. */
		for(unsigned i = 0; i < VP_DAMAGE_KEPT; i++)
			damage->used[i] = false;
		damage->any = false;
		return false;
	}
	if(damaged)
	{
		damage->frames[damage->next] = frame;
		damage->used[damage->next] = true;
		damage->next = (damage->next + 1) % VP_DAMAGE_KEPT;
		damage->newest = frame;
		damage->any = true;
	}
	return damaged;
}

#endif

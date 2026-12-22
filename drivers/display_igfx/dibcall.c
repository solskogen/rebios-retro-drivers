/*****************************************************************************

Copyright (c) 2022  Michal Necasek
              2023  Jaroslav Hensl

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.

*****************************************************************************/

#include "winhack.h"
#include <gdidefs.h>
#include <dibeng.h>
#include <minivdd.h>
#include <string.h>

#include "minidrv.h"
#include "cursor.h"

#include "3d_accel.h"

DWORD mouse_buf_lin = 0;
void __far* mouse_buf = NULL;
BOOL mouse_vxd = FALSE;

/*
 * What's this all about? Most of the required exported driver functions can
 * be passed straight to the DIB Engine. The DIB Engine in some cases requires
 * an additional parameter.
 *
 * See the dibthunk.asm module for functions that can be handled easily. Note
 * that although the logic could be implemented in C, it can be done more
 * efficiently in assembly. Forwarders turn into simple jumps, and functions
 * with an extra parameter can be implemented with very small overhead, saving
 * stack space and extra copying.
 *
 * This module deals with the very few functions that need additional logic but
 * are not hardware specific.
 */

#pragma code_seg( _TEXT )

void WINAPI __loadds MoveCursor(int absX, int absY)
{	
	if(wEnabled)
	{
		if(mouse_vxd)
		{
			mouse_move(absX, absY);
		}
		else
		{
			DIB_MoveCursorExt(absX, absY, lpDriverPDevice);
		}
	}
}

static size_t mouse_cursor_size(CURSORSHAPE __far *lpCursor)
{
	size_t s = 0;
	s = ((lpCursor->cx + 7)/8) * lpCursor->cy; // size of AND mask
	
	if(s == 0)
		return 0;	
	
	if(lpCursor->BitsPixel == 1)
	{
		s += ((lpCursor->cx + 7)/8) * lpCursor->cy; // size of XOR mask 1bpp
	}
	else
	{
		s += ((lpCursor->BitsPixel + 7)/8) * lpCursor->cx * lpCursor->cy; // size of XOR mask (mode bpp)
	}
	
	s += sizeof(CURSORSHAPE);
	
	return s;
}

WORD WINAPI __loadds SetCursor_driver(CURSORSHAPE __far *lpCursor)
{
	if(wEnabled)
	{
		if(mouse_vxd)
		{
			if(lpCursor != NULL)
			{
				size_t ms = mouse_cursor_size(lpCursor);
				if(ms > 0)
				{
					_fmemcpy(mouse_buf, lpCursor, ms);
					if(mouse_load())
					{
						return 1;
					}
					return 0;
				}
			}
			mouse_hide();
			return 1;
		}
		else
		{
			DIB_SetCursorExt(lpCursor, lpDriverPDevice);
			return 1;
		}
		
	}
	
	return 0;
}

/* Exported as DISPLAY.104 */
void WINAPI __loadds CheckCursor( void )
{
	if(wEnabled)
	{
		if(!mouse_vxd)
		{
			DIB_CheckCursorExt(lpDriverPDevice);
		}
	}
}

/* If there is no hardware screen-to-screen BitBlt, there's no point in
 * this and we can just forward BitBlt to the DIB Engine.
 */
#ifdef HWBLT

#define ROP3_SRCCOPY    0x00CC0020UL

/* Fast 32-bit ring-0 BitBlt for primary-screen SRCCOPY (window moves/scrolls).
 * Solid/pattern fills go through DIB_BitBlt directly into WB-cached WRAM so
 * DIBENG handles brush realization and color formats accurately at all bpps. */
BOOL WINAPI __loadds BitBlt( LPDIBENGINE lpDestDev, WORD wDestX, WORD wDestY, LPPDEVICE lpSrcDev,
                    WORD wSrcX, WORD wSrcY, WORD wXext, WORD wYext, DWORD dwRop3,
                    LPBRUSH lpPBrush, LPDRAWMODE lpDrawMode )
{
    if( dwRop3 == ROP3_SRCCOPY && wEnabled && mouse_vxd && hda != NULL &&
        lpDestDev != NULL && lpDestDev == lpDriverPDevice &&
        lpSrcDev == (LPPDEVICE)lpDestDev &&
        wXext > 0 && wYext > 0 ) {
        WORD dstFlags = lpDestDev->deFlags;
        if( (dstFlags & (VRAM | BUSY | PALETTE_XLAT | BANKEDVRAM | NOT_FRAMEBUFFER)) == VRAM &&
            lpDestDev->deBitsOffset == hda->surface &&
            (short)wDestX >= 0 && (short)wDestY >= 0 &&
            (short)wSrcX >= 0 && (short)wSrcY >= 0 &&
            ((DWORD)wDestX + (DWORD)wXext) <= lpDestDev->deWidth &&
            ((DWORD)wDestY + (DWORD)wYext) <= lpDestDev->deHeight &&
            ((DWORD)wSrcX + (DWORD)wXext) <= lpDestDev->deWidth &&
            ((DWORD)wSrcY + (DWORD)wYext) <= lpDestDev->deHeight ) {
            if( wDestX == wSrcX && wDestY == wSrcY ) {
                return( TRUE );
            }
            if( FBHDA_blit_copy( wDestX, wDestY, wSrcX, wSrcY, wXext, wYext ) ) {
                return( TRUE );
            }
        }
    }
    return( DIB_BitBlt( lpDestDev, wDestX, wDestY, lpSrcDev, wSrcX, wSrcY, wXext, wYext, dwRop3, lpPBrush, lpDrawMode ) );
}

#endif

#ifndef ETO_GLYPH_INDEX
#define ETO_GLYPH_INDEX 0x0010
#endif

DWORD WINAPI __loadds ExtTextOut( LPDIBENGINE lpDestDev, WORD wDestXOrg, WORD wDestYOrg, LPRECT lpClipRect,
                                        LPSTR lpString, int wCount, LPFONTINFO lpFontInfo, LPDRAWMODE lpDrawMode,
                                        LPTEXTXFORM lpTextXForm, LPSHORT lpCharWidths, LPRECT lpOpaqueRect, WORD wOptions )
{
	return DIB_ExtTextOut(lpDestDev, wDestXOrg, wDestYOrg, lpClipRect, lpString, wCount, lpFontInfo, lpDrawMode, lpTextXForm, lpCharWidths, lpOpaqueRect, wOptions);
}

BOOL WINAPI __loadds DDIGammaRamp(LPDIBENGINE lpDev, BOOL fGetSet, LPARAM lpGammaRamp)
{
	BOOL rc;
	if(fGetSet)
	{
		rc = FBHDA_gamma_set((VOID FBPTR)lpGammaRamp, sizeof(WORD)*256*3);
		dbg_printf("set the ramp: %d\n", rc);
	}
	else
	{
		rc = FBHDA_gamma_get((VOID FBPTR)lpGammaRamp, sizeof(WORD)*256*3);
		dbg_printf("get the ramp\n");
	}
	
	return rc;
}

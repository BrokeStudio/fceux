#ifndef FCEUX_BOARDS_RAINBOW_H
#define FCEUX_BOARDS_RAINBOW_H

#include "../types.h"

// Rainbow external shared buffers/vars
extern int RNBWHack;
extern uint8 *RNBWHackExNTARAMPtr;
extern uint8 *RNBWHackVROMPtr;
extern uint32 RNBWHackVROMMask;
extern uint8 RNBWHackNTbank[5];
extern uint8 RNBWHackNTcontrol[5];
extern uint8 RNBWHackBGBankOffset;
extern uint8 RNBWHackCurSprite;
extern uint8 RNBWHackSplitEnable;
extern uint8 RNBWHackWindowXStartTile;
extern uint8 RNBWHackWindowXEndTile;
extern uint8 RNBWHackWindowYStart;
extern uint8 RNBWHackWindowYEnd;
extern uint8 RNBWHackSplitXScroll;
extern uint8 RNBWHackSplitYScroll;
extern uint8 *RNBWHackSplitNTARAMPtr;
extern uint8 RNBWHackFillTile, RNBWHackFillAttr;

// Both endpoints are inclusive. Reversed bounds wrap on the corresponding axis.
inline bool RainbowInRange(int value, int start, int end)
{
	return start <= end ? (value >= start && value <= end) : (value >= start || value <= end);
}

inline bool RainbowInSplit(int screenTileX, int screenY)
{
	return RNBWHackSplitEnable && screenY >= 0 && screenY < 240 &&
				 RainbowInRange(screenTileX, RNBWHackWindowXStartTile, RNBWHackWindowXEndTile) &&
				 RainbowInRange(screenY, RNBWHackWindowYStart, RNBWHackWindowYEnd);
}

struct RainbowSplitSource
{
	int tileX, tileY, fineY;
};

// $4121 selects a 256 KiB block, and the tile's low six extension bits select a 4 KiB bank.
inline uint8 *RainbowGetExtendedCHR(uint32 address, int extOffset)
{
	const uint32 bank = (RNBWHackBGBankOffset << 6) | (RNBWHackExNTARAMPtr[extOffset] & 0x3F);
	return RNBWHackVROMPtr + (((bank << 12) | (address & 0xFFF)) & RNBWHackVROMMask);
}

uint8 *RainbowGetSplitCHR(uint32 address, const RainbowSplitSource &source);

// Scroll from the absolute screen column and visible scanline, independent of the window bounds.
inline RainbowSplitSource RainbowGetSplitSource(int screenTileX, int screenY)
{
	const int tileX = (screenTileX + RNBWHackSplitXScroll) & 31;
	const int sourceY = (screenY + RNBWHackSplitYScroll) % 240;
	return {tileX, sourceY >> 3, sourceY & 7};
}

inline bool RainbowFillEnabled(int nt)
{
	return (RNBWHackNTcontrol[nt] & 0x20) != 0;
}

#endif

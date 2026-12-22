/* FCE Ultra - NES/Famicom Emulator
 *
 * Copyright notice for this file:
 *  Copyright (C) 2021-2026 Broke Studio
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

// mapper 682 - Rainbow mapper by Broke Studio
//
// documentation available here: https://github.com/BrokeStudio/rainbow-net

#include "mapinc.h"
#include "rainbow.h"
#include "../ines.h"
#include "rainbow_esp.h"
#include "RNBW/bootrom_chr.h"

#include <algorithm>
#include <string>

#ifndef RAINBOW_DEBUG_MAPPER
#define RAINBOW_DEBUG_MAPPER 0
#endif

#if RAINBOW_DEBUG_MAPPER >= 1
#define UDBG(...) FCEU_printf(__VA_ARGS__)
#else
#define UDBG(...)
#endif

#define MAPPER_PLATFORM_PCB 0
#define MAPPER_PLATFORM_EMU 1
#define MAPPER_PLATFORM_WEB 2
#define MAPPER_VERSION 1
#define MAPPER_PLATFORM_VERSION (MAPPER_PLATFORM_EMU << 5) | MAPPER_VERSION

#define MIRR_VERTICAL 0b00		// VRAM
#define MIRR_HORIZONTAL 0b01	// VRAM
#define MIRR_ONE_SCREEN 0b10	// VRAM [+ CHR-RAM]
#define MIRR_FOUR_SCREEN 0b11 // CHR-RAM

#define PRG_ROM_MODE_0 0b000 // 32K
#define PRG_ROM_MODE_1 0b001 // 16K + 16K
#define PRG_ROM_MODE_2 0b010 // 16K + 8K + 8K
#define PRG_ROM_MODE_3 0b011 // 8K + 8K + 8K + 8K
#define PRG_ROM_MODE_4 0b100 // 4K + 4K + 4K + 4K + 4K + 4K + 4K + 4K

#define PRG_RAM_MODE_0 0b0 // 8K
#define PRG_RAM_MODE_1 0b1 // 4K

#define CHR_CHIP_ROM 0b00			 // CHR-ROM
#define CHR_CHIP_RAM 0b01			 // CHR-RAM
#define CHR_CHIP_FPGA_RAM 0b10 // FPGA-RAM
#define CHR_CHIP_CIRAM 0b11		 // CIRAM

#define CHR_MODE_0 0b000 // 8K mode
#define CHR_MODE_1 0b001 // 4K mode
#define CHR_MODE_2 0b010 // 2K mode
#define CHR_MODE_3 0b011 // 1K mode
#define CHR_MODE_4 0b100 // 512B mode

#define CHIP_TYPE_PRG 0
#define CHIP_TYPE_CHR 1

#define NT_CIRAM 0b00
#define NT_CHR_RAM 0b01
#define NT_FPGA_RAM 0b10
#define NT_CHR_ROM 0b11

#define PRG_RAM_CHIP 0x10
#define PRG_ROM_CHIP 0x11
#define FPGA_RAM_CHIP 0x12
#define CIRAM_CHIP 0x13

#define CHR_ROM_CHIP 0x10
#define CHR_RAM_CHIP 0x11

#define SpriteON (PPU[1] & 0x10) // Show Sprite
#define ScreenON (PPU[1] & 0x08) // Show screen
#define PPUON (PPU[1] & 0x18)		 // PPU should operate
#define Sprite16 (PPU[0] & 0x20) // Sprites 8x16/8x8

static void RainbowReset(void);

// PRG banking
static uint8 prg_rom_mode, prg_ram_mode;
static uint16 prg[11]; // 0: $5000, 1: $6000, 2: $7000, 3: $8000, 4: $9000, etc

// CHR banking
static uint8 chr_chip, chr_mode;
static uint16 chr[16]; // 0: $0000, 1: $0200, 2: $0400, 3: $0800, 4: $0C00, etc

// PRG/CHR Memory
static uint32 PRGSIZE = 0;
static uint32 CHRSIZE = 0;

static uint8 *WRAM = NULL;
static int WRAMSIZE = 0; // max 512 KiB

static uint8 *FPGA_RAM = NULL;
const uint32 FPGA_RAMSIZE = 8 * 1024;

static uint8 *CHRRAM = NULL;
static int CHRRAMSIZE = 0; // max 512 KiB
static uint8 openBusCHR[0x2000];
static uint8 openBusNT[0x400];

// ???
static uint8 RNBWbattery = 0;
static uint8 reset_step = 0;

// Sprite extended mode
static uint8 chr_spr_ext_mode;
static uint8 SPR_bank_offset;
static uint8 SPR_bank[64];

// Slow OAM
static uint8 oamSlowPage, oamExtPage, oamSpriteLimit;
static uint8 oamCode[256 * 5 + 1]; // $4280-$4780, including the final RTS
static uint8 oamCodeLocked;

// Audio
static uint8 audio_output;
static uint8 audio_volume;

// Scanline IRQ
static bool S_IRQ_enable, S_IRQ_pending, S_IRQ_in_frame, S_IRQ_HBlank;
static uint8 S_IRQ_latch, S_IRQ_offset, S_IRQ_jitter_counter;
static uint8 S_IRQ_scanline, S_IRQ_last_ppu_scanline;

// additional flags to emulate hardware correctly
static float S_IRQ_dot_count;
static uint8 S_IRQ_ready, S_IRQ_last_SL_triggered;

// CPU parity counter
static uint8 C_parity_counter;

// CPU Cycle IRQ
static bool C_IRQ_enable, C_IRQ_reset, C_IRQ_pending, C_IRQ_IPCM_ack;
static int32 C_IRQLatch, C_IRQCount;

// vector redirection
static bool nmi_redirection, irq_redirection;
static uint16 nmi_address;
static uint16 irq_address;

// FPGA RAM auto R/W
static uint16 fpga_ram_auto_rw_address;
static uint8 fpga_ram_auto_rw_increment;

// ESP message IRQ
static bool esp_enable;
static bool esp_irq_enable;
static bool has_esp_message_received;
static uint8 rx_address, tx_address, rx_index;

// Flash memory
static uint8 flash_mode[2];
static uint8 flash_sequence[2];
static uint8 flash_id[2];

static uint8 *PRG_FLASHROM = NULL;
static uint8 *CHR_FLASHROM = NULL;

const bool S29AL008_TOP = false;
const bool S29AL016_TOP = true;
const bool S29JL032_TOP = false;
const bool S29GL064S_TOP = false;

static SFORMAT FlashRegs[] =
		{
				{&flash_mode, 2, "FMOD"},
				{&flash_sequence, 2, "FSEQ"},
				{&flash_id, 2, "FMID"},
				{0}};

static SFORMAT RainbowStateRegs[] =
		{
				// PRG banking
				{prg, 22, "PRG"},

				{&prg_rom_mode, 1, "RPRM"},
				{&prg_ram_mode, 1, "RWRM"},

				// CHR banking
				{chr, 32, "CHR"},
				{&chr_mode, 1, "CHRM"},
				{&chr_chip, 1, "CHRC"},

				// Sprite extended mode
				{&chr_spr_ext_mode, 1, "SPRE"},
				{SPR_bank, 64, "SPRB"},
				{&SPR_bank_offset, 1, "SPRO"},

				// Built-in OAM routines
				{&oamSlowPage, 1, "OSPG"},
				{&oamExtPage, 1, "OEPG"},
				{&oamSpriteLimit, 1, "OLIM"},
				{oamCode, sizeof(oamCode), "OCOD"},
				{&oamCodeLocked, 1, "OLCK"},

				// Nametables
				{&RNBWHackNTbank, 5, "NTBK"},
				{&RNBWHackNTcontrol, 5, "NTCT"},

				// Background extended mode
				{&RNBWHackBGBankOffset, 1, "BGBO"},

				// Window split mode
				{&RNBWHackSplitEnable, 1, "WENA"},
				{&RNBWHackWindowXStartTile, 1, "WXST"},
				{&RNBWHackWindowXEndTile, 1, "WXEN"},
				{&RNBWHackWindowYStart, 1, "WYST"},
				{&RNBWHackWindowYEnd, 1, "WYEN"},
				{&RNBWHackSplitXScroll, 1, "WXSC"},
				{&RNBWHackSplitYScroll, 1, "WYSC"},

				// manque les bornes et le scroll de la fenêtre
				// audio_output et audio_volume

				// Fill mode
				{&RNBWHackFillTile, 1, "FILI"},
				{&RNBWHackFillAttr, 1, "FILA"},

				// Vector redirection
				{&nmi_redirection, 1, "NMIE"},
				{&irq_redirection, 1, "IRQE"},
				{&nmi_address, 2, "NMIA"},
				{&irq_address, 2, "IRQA"},

				// FPGA RAM auto R/W
				{&fpga_ram_auto_rw_address, 2, "FRWA"},
				{&fpga_ram_auto_rw_increment, 1, "FRWI"},

				// Audio
				{&audio_output, 1, "AUDO"},
				{&audio_volume, 1, "AUDV"},

				// Scanline IRQ
				{&S_IRQ_enable, 1, "PPUE"},
				{&S_IRQ_pending, 1, "PPUP"},
				{&S_IRQ_in_frame, 1, "PPUF"},
				{&S_IRQ_scanline, 1, "PPUC"},
				{&S_IRQ_last_ppu_scanline, 1, "PPUS"},
				{&S_IRQ_HBlank, 1, "PPUH"},
				{&S_IRQ_latch, 1, "PPUL"},
				{&S_IRQ_jitter_counter, 1, "PPUJ"},
				{&S_IRQ_offset, 1, "PPUO"},
				{&S_IRQ_dot_count, 4, "PPUD"},
				{&S_IRQ_ready, 1, "PPUR"},
				{&S_IRQ_last_SL_triggered, 1, "PPUT"},

				// CPU parity counter
				{&C_parity_counter, 1, "CPAR"},

				// CPU cycle IRQ
				{&C_IRQ_enable, 1, "CPUE"},
				{&C_IRQ_pending, 1, "CPUP"},
				{&C_IRQ_reset, 1, "CPUR"},
				{&C_IRQ_IPCM_ack, 1, "CPIA"},
				{&C_IRQLatch, 4, "CPUL"},
				{&C_IRQCount, 4, "CPUC"},

				// ESP
				{&has_esp_message_received, 1, "ESPP"},
				{&esp_enable, 1, "ESPE"},
				{&esp_irq_enable, 1, "ESPI"},

				{0}};

static void (*sfun[3])(void);
static uint8 vpsg1[8];
static uint8 vpsg2[4];
static int32 cvbc[3];
static int32 vcount[3];
static int32 dcount[2];

static uint8 IPCM[3];

static SFORMAT SStateRegs[] =
		{
				{vpsg1, 8, "PSG1"}, // SQ 1+2
				{vpsg2, 4, "PSG2"}, // SAW
				{0}};

static RainbowEsp *esp = nullptr;
static bool esp_message_sent;

static void esp_check_new_message()
{
	// get new message if needed
	if (esp_enable && !has_esp_message_received && esp->getDataReadyIO())
	{
		uint8 message_length = esp->tx();
		FPGA_RAM[0x1800 + (rx_address << 8)] = message_length;
		for (uint8 i = 0; i < message_length; i++)
		{
			FPGA_RAM[0x1800 + (rx_address << 8) + 1 + i] = esp->tx();
		}
		rx_index = 0;
		has_esp_message_received = true;
	}
}

extern int linestartts;

static inline int RainbowGetScanline()
{
	return newppu ? newppu_get_scanline() - 1 : scanline;
}

static inline int RainbowGetDot()
{
	if (newppu)
		return newppu_get_dot();

	int dot = PAL ? ((timestamp * 48 - linestartts) / 15)
								: ((timestamp * 48 - linestartts) >> 4);

	return dot - 16;
}

static uint8 GetIRQStatus()
{
	return (S_IRQ_enable && S_IRQ_pending ? 0x80 : 0) |
				 (C_IRQ_enable && C_IRQ_pending ? 0x40 : 0) |
				 (esp_irq_enable && has_esp_message_received ? 0x01 : 0);
}

static void UpdateIRQLine()
{
	if (GetIRQStatus())
		X6502_IRQBegin(FCEU_IQEXT);
	else
		X6502_IRQEnd(FCEU_IQEXT);
}

static void AcknowledgeCPUIRQ()
{
	C_IRQ_pending = false;
	C_IRQ_enable = C_IRQ_reset;
	UpdateIRQLine();
}

static void ResetScanlineTracking()
{
	S_IRQ_in_frame = false;
	S_IRQ_scanline = 0;
	S_IRQ_last_ppu_scanline = 0xFF;
	S_IRQ_pending = false;
	S_IRQ_ready = 0;
	S_IRQ_last_SL_triggered = 0xFF;
}

static void RainbowIRQ(int a)
{
	// Scanline IRQ
	int sl = RainbowGetScanline();
	int dot = RainbowGetDot();

	if (S_IRQ_pending)
		S_IRQ_jitter_counter += a;
	else
		S_IRQ_jitter_counter = 0;

	// The New PPU reports -1 during pre-render. The Old PPU can stay
	// at 240 throughout VBlank and wrap directly to line 0.
	if (!PPUON || sl < 0 || sl >= 241)
	{
		ResetScanlineTracking();
	}
	else
	{
		if (!S_IRQ_in_frame || sl < S_IRQ_last_ppu_scanline)
		{
			ResetScanlineTracking();
			S_IRQ_in_frame = true;
		}
		else if (sl != S_IRQ_last_ppu_scanline)
			++S_IRQ_scanline;
		S_IRQ_last_ppu_scanline = (uint8)sl;

		// this is kind of hacky but result is pretty close to hardware
		if (S_IRQ_latch < 242 && S_IRQ_scanline == S_IRQ_latch &&
				!S_IRQ_ready && !S_IRQ_pending &&
				S_IRQ_scanline != S_IRQ_last_SL_triggered)
		{
			S_IRQ_ready = 1;
			S_IRQ_dot_count = (float)dot;
			if (PAL)
				S_IRQ_dot_count -= a * 3.2;
			else
				S_IRQ_dot_count -= (float)a * 3;
		}

		if ((S_IRQ_ready == 1) && !S_IRQ_pending)
		{
			if (PAL)
				S_IRQ_dot_count += (float)a * 3.2;
			else
				S_IRQ_dot_count += (float)a * 3;

			int dotTarget = (S_IRQ_offset * 2);
			if (PAL)
				dotTarget += 20;
			else
				dotTarget += 24;

			if (((int)S_IRQ_dot_count) >= dotTarget)
			{
				S_IRQ_ready = 2;
				S_IRQ_last_SL_triggered = S_IRQ_latch;
			}
		}

		if (S_IRQ_enable && !S_IRQ_pending & (S_IRQ_ready == 2))
		{
			S_IRQ_pending = true;
			S_IRQ_ready = 0;
			S_IRQ_jitter_counter = 0;
		}
	}

	S_IRQ_HBlank = S_IRQ_in_frame && dot >= 256;

	// A zero counter stays stopped. Only acknowledgement copies A to E.
	if (C_IRQ_enable && C_IRQCount > 0)
	{
		if (a < C_IRQCount)
			C_IRQCount -= a;
		else
		{
			C_IRQ_pending = true;
			// A hook can span several periods. Keep the cycles after expiry.
			int32 elapsed = a - C_IRQCount;
			C_IRQCount = C_IRQLatch ? C_IRQLatch - (elapsed % C_IRQLatch) : 0;
		}
	}

	if (esp_irq_enable)
		esp_check_new_message();

	UpdateIRQLine();
}

struct PRGMapping
{
	uint32 base;
	uint32 size;
	int chip;
	uint32 bank;
};

static PRGMapping ResolvePRGMapping(uint32 address)
{
	unsigned int shift;
	if (address < 0x8000)
	{
		switch (prg_ram_mode)
		{
		case PRG_RAM_MODE_0: // 8K
			shift = 13;
			break;

		case PRG_RAM_MODE_1: // 4K + 4K
			shift = 12;
			break;

		default:
			return {};
		}
	}
	else
	{
		switch (prg_rom_mode)
		{
		case PRG_ROM_MODE_0: // 32K
			shift = 15;
			break;

		case PRG_ROM_MODE_1: // 16K + 16K
			shift = 14;
			break;

		case PRG_ROM_MODE_2: // 16K + 8K + 8K
			shift = address < 0xC000 ? 14 : 13;
			break;

		case PRG_ROM_MODE_3: // 8K + 8K + 8K + 8K
			shift = 13;
			break;

		case PRG_ROM_MODE_4: // 4K + 4K + 4K + 4K + 4K + 4K + 4K + 4K
			shift = 12;
			break;

		default:
			return {};
		}
	}

	const uint32 size = 1 << shift;
	const uint32 base = address & ~(size - 1);
	const uint16 selection = prg[(base - 0x5000) >> 12];

	if (!(selection & 0x8000))
		return {base, size, PRG_ROM_CHIP, selection & 0x7FFFu};

	if (base < 0x8000)
	{
		if (selection & 0x4000)
			return {base, size, FPGA_RAM_CHIP, selection & ((FPGA_RAMSIZE >> shift) - 1)};

		return {base, size, PRG_RAM_CHIP, selection & ((0x80000u >> shift) - 1)};
	}

	// Let setprg*r mirror the bank against the installed WRAM size.
	return {base, size, PRG_RAM_CHIP, selection & 0x07FFu};
}

static void Sync(void)
{
	uint8 cart_chr_map;

	for (uint32 address = 0x6000; address < 0x10000;)
	{
		const PRGMapping mapping = ResolvePRGMapping(address);
		switch (mapping.size)
		{
		case 0x1000:
			setprg4r(mapping.chip, mapping.base, mapping.bank);
			break;

		case 0x2000:
			setprg8r(mapping.chip, mapping.base, mapping.bank);
			break;

		case 0x4000:
			setprg16r(mapping.chip, mapping.base, mapping.bank);
			break;

		case 0x8000:
			setprg32r(mapping.chip, mapping.base, mapping.bank);
			break;
		}

		if (!mapping.size)
			break;
		address += mapping.size;
	}

	// $5000-$5fff - 4K FPGA-RAM
	setprg4r(FPGA_RAM_CHIP, 0x5000, prg[0] & 0x01);

	// $4800-$4fff
	setprg2r(FPGA_RAM_CHIP, 0x4800, 3);

	// CHR
	switch (chr_chip)
	{
	case CHR_CHIP_ROM:
		RNBWHackVROMPtr = CHR_FLASHROM ? CHR_FLASHROM : openBusCHR;
		// With no ROM, keep only the address bits that determine the open-bus value.
		// This also zeros the bank offset that extended sprites add to the PPU address.
		RNBWHackVROMMask = CHR_FLASHROM ? CHRSIZE - 1 : 0xFF;
		break;
	case CHR_CHIP_RAM:
		RNBWHackVROMPtr = CHRRAM;
		RNBWHackVROMMask = CHRRAMSIZE - 1;
		break;
	case CHR_CHIP_FPGA_RAM:
		RNBWHackVROMPtr = FPGA_RAM;
		RNBWHackVROMMask = FPGA_RAMSIZE - 1;
		break;
	case CHR_CHIP_CIRAM:
		RNBWHackVROMPtr = NTARAM;
		RNBWHackVROMMask = sizeof(NTARAM) - 1;
		break;
	}

	if (chr_chip == CHR_CHIP_CIRAM)
	{
		for (uint32 addr = 0; addr < 0x2000; addr += 0x800)
			setchr2r(CIRAM_CHIP, addr, 0);
	}
	else if (chr_chip == CHR_CHIP_FPGA_RAM)
	{
		setchr4r(FPGA_RAM_CHIP, 0x0000, 0);
		setchr4r(FPGA_RAM_CHIP, 0x1000, 0);
	}
	else
	{
		cart_chr_map = chr_chip + 0x10;
		switch (chr_mode)
		{
		case CHR_MODE_0:
			setchr8r(cart_chr_map, chr[0] & 0x03FF);
			break;
		case CHR_MODE_1:
			setchr4r(cart_chr_map, 0x0000, chr[0] & 0x07FF);
			setchr4r(cart_chr_map, 0x1000, chr[1] & 0x07FF);
			break;
		case CHR_MODE_2:
			setchr2r(cart_chr_map, 0x0000, chr[0] & 0x0FFF);
			setchr2r(cart_chr_map, 0x0800, chr[1] & 0x0FFF);
			setchr2r(cart_chr_map, 0x1000, chr[2] & 0x0FFF);
			setchr2r(cart_chr_map, 0x1800, chr[3] & 0x0FFF);
			break;
		case CHR_MODE_3:
			for (uint8 i = 0; i < 8; i++)
			{
				setchr1r(cart_chr_map, i << 10, chr[i] & 0x1FFF);
			}
			break;
		case CHR_MODE_4:
		default:
			for (uint8 i = 0; i < 16; i++)
			{
				setchr512r(cart_chr_map, i << 9, chr[i] & 0x3FFF);
			}
			break;
		}
	}

	for (int i = 0; i < 4; i++)
	{
		const uint8 bank = RNBWHackNTbank[i];
		const uint8 chip = RNBWHackNTcontrol[i] >> 6;

		switch (chip)
		{
		case NT_CIRAM:
			setntamem(NTARAM + 0x400 * (bank & 0x01), 1, i);
			break;
		case NT_CHR_RAM:
		{
			const int bank_count = CHRRAMSIZE / 0x400;
			if (CHRRAM && bank_count > 0)
				setntamem(CHRRAM + 0x400 * (bank % bank_count), 1, i);
			else
				setntamem(openBusNT, 0, i);
			break;
		}
		case NT_FPGA_RAM:
			setntamem(FPGA_RAM + 0x400 * (bank & 0x03), 1, i);
			break;
		case NT_CHR_ROM:
			setntamem(CHR_FLASHROM ? CHR_FLASHROM + 0x400 * bank : openBusNT, 0, i);
			break;
		}
	}

	RNBWHackSplitNTARAMPtr = FPGA_RAM + 0x400 * (RNBWHackNTbank[4] & 0x03);
}

static DECLFW(RNBW_ExpAudioWr)
{
	uint8 i;
	if (A >= 0x41A0 && A <= 0x41A2)
	{
		i = A & 3; // 0, 1, 2
		vpsg1[i] = V;
		if (sfun[0])
			sfun[0]();
	}
	else if (A >= 0x41A3 && A <= 0x41A5)
	{
		i = 4 | ((A - 3) & 3); // 4, 5, 6
		vpsg1[i] = V;
		if (sfun[1])
			sfun[1]();
	}
	else if (A >= 0x41A6 && A <= 0x41A8)
	{
		i = (A - 6) & 3; // 0, 1, 2
		vpsg2[i] = V;
		if (sfun[2])
			sfun[2]();
	}
}

static DECLFR(RNBW_0x4011Rd)
{
	if (C_IRQ_IPCM_ack)
		AcknowledgeCPUIRQ();

	if (!(audio_output & 0x04))
		return X.DB;

	uint8 IPCM_val = ((IPCM[0] + IPCM[1] + IPCM[2]) & 0x3F) << 1;
	return IPCM_val;
}

static void GenerateOAMCode(bool extended)
{
	const uint8 page = extended ? oamExtPage : oamSlowPage;
	const uint8 *source = FPGA_RAM + 0x1800 + (page << 8);
	const unsigned count = (oamSpriteLimit + 1) * (extended ? 1 : 4);
	uint8 *code = oamCode + (extended ? 2 : 0);
	for (unsigned i = 0; i < count; ++i)
	{
		*code++ = 0xA9; // LDA #value
		*code++ = source[extended ? i * 4 : i];
		*code++ = 0x8D; // STA $42xx or $2004
		*code++ = extended ? i : 0x04;
		*code++ = extended ? 0x42 : 0x20;
	}
	*code = 0x60; // RTS
}

static DECLFR(RNBW_0x4100Rd)
{
	if (A >= 0x4280 && A < 0x4280 + sizeof(oamCode))
	{
		if (!fceuindbg)
		{
			if (!oamCodeLocked && A == 0x4280)
			{
				GenerateOAMCode(false);
				oamCodeLocked = 1;
			}
			else if (A >= 0x4282)
			{
				if (!oamCodeLocked && A == 0x4282)
					GenerateOAMCode(true);
				oamCodeLocked = 0;
			}
		}
		return oamCode[A - 0x4280];
	}

	switch (A)
	{
	case 0x4100:
		return (prg_ram_mode << 7) | prg_rom_mode;
	case 0x4120:
		return (chr_chip << 6) | (chr_spr_ext_mode << 5) | (RNBWHackSplitEnable << 4) | chr_mode;
	case 0x4150:
		return S_IRQ_in_frame ? S_IRQ_scanline : 0xFF;
	case 0x4151:
	{
		uint8 rv = (S_IRQ_HBlank ? 0x80 : 0) | (S_IRQ_in_frame ? 0x40 : 0);
		S_IRQ_pending = false;
		S_IRQ_ready = 0;
		UpdateIRQLine();
		return rv;
	}
	case 0x4154:
		return S_IRQ_jitter_counter;

		// CPU parity
	case 0x4157:
		return (((timestampbase + timestamp) & 1) ^ C_parity_counter) ? 0x80 : 0x00;

		// FPGA RAM auto R/W
	case 0x415F:
	{
		uint8_t retval = FPGA_RAM[fpga_ram_auto_rw_address];
		fpga_ram_auto_rw_address += fpga_ram_auto_rw_increment;
		return retval;
	}
	case 0x4160:
		return MAPPER_PLATFORM_VERSION;
	case 0x4161:
		return GetIRQStatus();

		// ESP - WiFi
	case 0x4190:
	{
		uint8 esp_enable_flag = esp_enable ? 0x01 : 0x00;
		uint8 irq_enable_flag = esp_irq_enable ? 0x02 : 0x00;
		UDBG("RAINBOW read flags %04x => %02xs\n", A, esp_enable_flag | irq_enable_flag);
		return esp_enable_flag | irq_enable_flag;
	}
	case 0x4191:
	{
		esp_check_new_message();
		UpdateIRQLine();
		uint8 esp_message_received_flag = has_esp_message_received ? 0x80 : 0;
		uint8 esp_rts_flag = esp->getDataReadyIO() ? 0x40 : 0x00;
		return esp_message_received_flag | esp_rts_flag;
	}
	case 0x4192:
		return esp_message_sent ? 0x80 : 0;
	default:
		return CartBR(A);
	}
}

uint8 RainbowFlashID(uint8 chip, uint32 A);

static DECLFR(RNBW_0x4800Rd)
{
	if (nmi_redirection)
	{
		if (A == 0xFFFA)
			return nmi_address & 0xFF;
		if (A == 0xFFFB)
			return nmi_address >> 8;
	}

	if (irq_redirection)
	{
		if (A == 0xFFFE)
			return irq_address & 0xFF;
		if (A == 0xFFFF)
			return irq_address >> 8;
	}

	if (A >= 0x6000 && flash_id[CHIP_TYPE_PRG])
		return RainbowFlashID(CHIP_TYPE_PRG, A);

	return CartBR(A);
}

static DECLFW(RNBW_0x4100Wr)
{
	switch (A)
	{
	// Mapper configuration
	case 0x4100:
		prg_rom_mode = V & 0x07;
		prg_ram_mode = (V & 0x80) >> 7;
		Sync();
		break;
	// PRG banking
	case 0x4106:
	case 0x4107:
	case 0x4108:
	case 0x4109:
	case 0x410A:
	case 0x410B:
	case 0x410C:
	case 0x410D:
	case 0x410E:
	case 0x410F:
	{
		int bank = (A & 0x0f) - 5;
		prg[bank] = (prg[bank] & 0x00FF) | (V << 8);
		Sync();
		break;
	}
	case 0x4115:
		prg[0] = V & 0x01;
		Sync();
		break;
	case 0x4116:
	case 0x4117:
	case 0x4118:
	case 0x4119:
	case 0x411A:
	case 0x411B:
	case 0x411C:
	case 0x411D:
	case 0x411E:
	case 0x411F:
	{
		int bank = (A & 0x0f) - 5;
		prg[bank] = (prg[bank] & 0xFF00) | V;
		Sync();
		break;
	}
	// CHR banking / chip selector / vertical split-screen / sprite extended mode
	case 0x4120:
		chr_chip = (V & 0xC0) >> 6;
		chr_spr_ext_mode = (V & 0x20) >> 5;
		RNBWHackSplitEnable = (V & 0x10) >> 4;
		chr_mode = V & 0x07;
		Sync();
		break;
	case 0x4121:
		RNBWHackBGBankOffset = V & 0x1F;
		break;
	// Fill-mode
	case 0x4124:
		RNBWHackFillTile = V;
		break;
	case 0x4125:
		RNBWHackFillAttr = V & 0x03;
		break;
	// Nametables bank
	case 0x4126:
		RNBWHackNTbank[0] = V;
		Sync();
		break;
	case 0x4127:
		RNBWHackNTbank[1] = V;
		Sync();
		break;
	case 0x4128:
		RNBWHackNTbank[2] = V;
		Sync();
		break;
	case 0x4129:
		RNBWHackNTbank[3] = V;
		Sync();
		break;
	case 0x412E:
		RNBWHackNTbank[4] = V;
		Sync();
		break;
	// Nametables control
	case 0x412A:
		RNBWHackNTcontrol[0] = V;
		Sync();
		break;
	case 0x412B:
		RNBWHackNTcontrol[1] = V;
		Sync();
		break;
	case 0x412C:
		RNBWHackNTcontrol[2] = V;
		Sync();
		break;
	case 0x412D:
		RNBWHackNTcontrol[3] = V;
		Sync();
		break;
	case 0x412F:
		RNBWHackNTcontrol[4] = V;
		Sync();
		break;
	// CHR banking
	case 0x4130:
	case 0x4131:
	case 0x4132:
	case 0x4133:
	case 0x4134:
	case 0x4135:
	case 0x4136:
	case 0x4137:
	case 0x4138:
	case 0x4139:
	case 0x413A:
	case 0x413B:
	case 0x413C:
	case 0x413D:
	case 0x413E:
	case 0x413F:
	{
		int bank = A & 0x0f;
		chr[bank] = (chr[bank] & 0x00FF) | (V << 8);
		Sync();
		break;
	}
	case 0x4140:
	case 0x4141:
	case 0x4142:
	case 0x4143:
	case 0x4144:
	case 0x4145:
	case 0x4146:
	case 0x4147:
	case 0x4148:
	case 0x4149:
	case 0x414A:
	case 0x414B:
	case 0x414C:
	case 0x414D:
	case 0x414E:
	case 0x414F:
	{
		int bank = A & 0x0f;
		chr[bank] = (chr[bank] & 0xFF00) | V;
		Sync();
		break;
	}
	// Scanline IRQ
	case 0x4150:
		S_IRQ_latch = V;
		break;
	case 0x4151:
		S_IRQ_enable = true;
		UpdateIRQLine();
		break;
	case 0x4152:
		S_IRQ_pending = false;
		S_IRQ_enable = false;
		UpdateIRQLine();
		break;
	case 0x4153:
		if (V == 0)
			S_IRQ_offset = 1;
		else if (V > 170)
			S_IRQ_offset = 170;
		else
			S_IRQ_offset = V;
		break;
	// CPU parity
	case 0x4157:
		C_parity_counter = (timestampbase + timestamp) & 1;
		break;
	// CPU Cycle IRQ
	case 0x4158:
		C_IRQLatch &= 0x00FF;
		C_IRQLatch |= V << 8;
		break;
	case 0x4159:
		C_IRQLatch &= 0xFF00;
		C_IRQLatch |= V;
		break;
	case 0x415A:
		C_IRQ_pending = false;
		C_IRQ_enable = V & 0x01;
		C_IRQ_reset = (V & 0x02) >> 1;
		C_IRQ_IPCM_ack = (V & 0x04) >> 2;
		if (C_IRQ_enable)
			C_IRQCount = C_IRQLatch;
		UpdateIRQLine();
		break;
	case 0x415B:
		AcknowledgeCPUIRQ();
		break;
	// FPGA RAM auto R/W
	case 0x415C:
		fpga_ram_auto_rw_address = (fpga_ram_auto_rw_address & 0x00FF) | ((V & 0x1F) << 8);
		break;
	case 0x415D:
		fpga_ram_auto_rw_address = (fpga_ram_auto_rw_address & 0x1F00) | (V);
		break;
	case 0x415E:
		fpga_ram_auto_rw_increment = V;
		break;
	case 0x415F:
	{
		FPGA_RAM[fpga_ram_auto_rw_address] = V;
		fpga_ram_auto_rw_address = (fpga_ram_auto_rw_address + fpga_ram_auto_rw_increment) & 0x1FFF;
		break;
	}
	// Vector redirection
	case 0x416B:
		nmi_redirection = V & 1;
		irq_redirection = V & 2;
		break;
	case 0x416C:
		nmi_address = (nmi_address & 0x00FF) | (V << 8);
		break;
	case 0x416D:
		nmi_address = (nmi_address & 0xFF00) | (V);
		break;
	case 0x416E:
		irq_address = (irq_address & 0x00FF) | (V << 8);
		break;
	case 0x416F:
		irq_address = (irq_address & 0xFF00) | (V);
		break;

	// Window Mode
	case 0x4170:
		RNBWHackWindowXStartTile = V & 0x1F;
		break;
	case 0x4171:
		RNBWHackWindowXEndTile = V & 0x1F;
		break;
	case 0x4172:
		RNBWHackWindowYStart = V;
		break;
	case 0x4173:
		RNBWHackWindowYEnd = V;
		break;
	case 0x4174:
		RNBWHackSplitXScroll = V & 0x1F;
		break;
	case 0x4175:
		RNBWHackSplitYScroll = std::min<uint8>(V, 239);
		break;
	// ESP - WiFi
	case 0x4190:
		esp_enable = V & 0x01;
		esp_irq_enable = V & 0x02;
		UpdateIRQLine();
		break;
	case 0x4191:
		if (esp_enable)
		{
			has_esp_message_received = false;
			esp_check_new_message();
			UpdateIRQLine();
		}
		else
			FCEU_printf("RAINBOW warning: $4190.0 is not set\n");
		break;
	case 0x4192:
		if (esp_enable)
		{
			esp_message_sent = false;
			uint8 message_length = FPGA_RAM[0x1800 + (tx_address << 8)];
			esp->rx(message_length);
			for (uint8 i = 0; i < message_length; i++)
			{
				esp->rx(FPGA_RAM[0x1800 + (tx_address << 8) + 1 + i]);
			}
			esp_message_sent = true;
			// A synchronous reply fills RX even when the CPU never polls $4191
			// and ESP interrupts are masked (e.g. double-buffered PCM).
			esp_check_new_message();
			UpdateIRQLine();
		}
		else
			FCEU_printf("RAINBOW warning: $4190.0 is not set\n");
		break;
	case 0x4193:
		rx_address = V & 0x07;
		break;
	case 0x4194:
		tx_address = V & 0x07;
		break;
	case 0x4240:
		SPR_bank_offset = V;
		break;
	case 0x4241:
		oamSlowPage = V & 0x07;
		break;
	case 0x4242:
		oamExtPage = V & 0x07;
		break;
	case 0x4243:
		oamSpriteLimit = V & 0x3F;
		break;
	case 0x41A9:
		audio_output = V & 0x07;
		break;
	case 0x41AA:
		for (auto func : sfun)
		{
			if (func)
				func();
		}
		audio_volume = V & 0x0F;
		break;
	}

	// $4200-$423F Sprite 4K bank lower bits
	if ((A >= 0x4200) && (A <= 0x423f))
		SPR_bank[A & 0x3F] = V;
}

extern uint32 NTRefreshAddr;

// $2007 can be read while the PPU is in the background phase.
// Mark CPU reads so they bypass fill and split while FCEUX handles PPUDATA buffering.
static readfunc readPPUData;
static bool readingPPUData;

static DECLFR(RainbowReadPPUData)
{
	readingPPUData = true;
	const uint8 value = readPPUData(A);
	readingPPUData = false;
	return value;
}

static bool RainbowGetNewPPUSplitSource(RainbowSplitSource &source)
{
	if (!newppu || !RNBWHackSplitEnable)
		return false;

	// BGData fetches tiles 2..33 at dots 0..255, then tiles 0..1 of the
	// next line at dots 320..335. Scanline 0 is the pre-render line.
	int sl = RainbowGetScanline();
	int dot = RainbowGetDot();
	const bool prefetch = dot >= 320;
	const int screenTileX = prefetch ? (dot - 320) / 8 : (dot / 8 + 2) & 31;
	const int screenY = sl - (prefetch ? 0 : 1);
	if (!RainbowInSplit(screenTileX, screenY))
		return false;

	source = RainbowGetSplitSource(screenTileX, screenY);
	return true;
}

uint8 *RainbowGetSplitCHR(uint32 address, const RainbowSplitSource &source)
{
	// Preserve the pattern table and bitplane selected by the PPU.
	address = (address & ~7u) | source.fineY;
	if (!RNBWHackVROMPtr)
		return openBusCHR + address;

	const uint8 control = RNBWHackNTcontrol[4];
	if (!(control & 2) || chr_chip == CHR_CHIP_FPGA_RAM || chr_chip == CHR_CHIP_CIRAM)
		return &VPage[address >> 9][address];

	// Extended tiles use a 4 KiB bank at the scrolled position, even in fill mode.
	const int offset = ((control & 0x0C) << 8) | (source.tileY << 5) | source.tileX;
	return RainbowGetExtendedCHR(address, offset);
}

static uint8 RainbowReadBackground(uint32 addr)
{
	// A tile fetch can also land in the attribute area (coarse Y 30/31).
	// BGData reads the tile at dot 0 and its attribute at dot 2 of each group.
	int dot = RainbowGetDot();
	const bool attribute = (addr & 0x3FF) >= 0x3C0 &&
												 (addr != NTRefreshAddr || (dot & 7) == 2);
	RainbowSplitSource source;
	const bool split = RainbowGetNewPPUSplitSource(source);
	const int nt = split ? 4 : ((NTRefreshAddr >> 10) & 3);

	// The new PPU selects a quadrant after the fetch. Repeat the two bits of $4125 in all four.
	if (RainbowFillEnabled(nt))
		return attribute ? RNBWHackFillAttr * 0x55 : RNBWHackFillTile;

	if (split)
	{
		const int tileX = source.tileX, tileY = source.tileY;
		const int offset = tileX | (tileY << 5);
		if (!attribute)
			return RNBWHackSplitNTARAMPtr[offset];

		// BGData selects a quadrant using the main scroll. Replicate the
		// window's palette so that selection cannot shift it a second time.
		const uint8 control = RNBWHackNTcontrol[4];
		if (control & 1)
		{
			const int extOffset = ((control & 0x0C) << 8) | offset;
			return (RNBWHackExNTARAMPtr[extOffset] >> 6) * 0x55;
		}
		const int attrOffset = 0x3C0 + (tileX >> 2) + ((tileY & 0x1C) << 1);
		const int shift = (tileX & 2) + ((tileY & 2) << 1);
		return ((RNBWHackSplitNTARAMPtr[attrOffset] >> shift) & 3) * 0x55;
	}

	// BGData selects the quadrant from the raw attribute byte below.
	// Only extended attributes supply a single palette for the whole tile.
	const uint8 control = RNBWHackNTcontrol[nt];
	if (attribute && (control & 1))
	{
		const int extOffset = ((control & 0x0C) << 8) | (NTRefreshAddr & 0x3FF);
		return (RNBWHackExNTARAMPtr[extOffset] >> 6) * 0x55;
	}

	return vnapage[nt][addr & 0x3FF];
}

uint8 FASTCALL RainbowPPURead(uint32 A)
{
	if (A < 0x2000) // pattern table / CHR data
	{
		uint32 address = A;
		if (chr_chip == CHR_CHIP_CIRAM)
		{
			address &= 0x7FF;
		}

		if (ppuphase == PPUPHASE_OBJ && SpriteON) // sprite fetch
		{
			if (chr_spr_ext_mode)
			{
				// $4240 supplies the upper bank bits shared by all sprites.
				const uint32 bankShift = Sprite16 ? 13 : 12;
				const uint32 upper = SPR_bank_offset & (Sprite16 ? 0x03 : 0x07);
				const uint32 bank = (upper << 8) | SPR_bank[RNBWHackCurSprite];
				const uint32 offset = address & ((1u << bankShift) - 1);
				return RNBWHackVROMPtr[((bank << bankShift) | offset) & RNBWHackVROMMask];
			}
			else
			{
				return VPage[address >> 9][address]; // TODO: FIXME?
			}
		}

		if (ppuphase == PPUPHASE_BG && ScreenON) // tile fetch
		{

			RainbowSplitSource source;
			if (!readingPPUData && RainbowGetNewPPUSplitSource(source))
				return *RainbowGetSplitCHR(A, source);

			uint8 *tmp = FCEUPPU_GetCHR(A, NTRefreshAddr);
			if (tmp == NULL)
				return X.DB;
			else
				return *tmp;
		}

		// default
		return FFCEUX_PPURead_Default(A);
	}

	if (A < 0x3F00 && !readingPPUData && ppuphase == PPUPHASE_BG && ScreenON)
		return RainbowReadBackground(A);

	return FFCEUX_PPURead_Default(A);
}

uint8 RainbowFlashID(uint8 chip, uint32 A)
{
	// Software ID mode is undefined by the datasheet for all but the lowest 2 addressable bytes,
	// but some tests of the chip currently being used found it repeats in 512-byte patterns.
	// http://forums.nesdev.com/viewtopic.php?p=178728#p178728

	const uint32 flash_size = (chip == CHIP_TYPE_CHR ? CHRSIZE : PRGSIZE) / 1024;

	uint32 aid = A & 0x1FF;
	switch (aid)
	{
	case 0x00:
		return 0x01; // 0x01 = Cypress
	case 0x02:
	{
		switch (flash_size)
		{
		case 1024:
			return S29AL008_TOP ? 0xDA : 0x5B; // S29AL008: 0xDA = top boot block | 0x5B = bottom boot block
		case 2048:
			return S29AL016_TOP ? 0xC4 : 0x49; // S29AL016: 0xC4 = top boot block | 0x49 = bottom boot block
		case 4096:
			return 0x7E; // S29JL032
		case 8192:
			return 0x7E; // S29GL064S
		default:
			return 0xFF;
		}
	}
	case 0x1C:
	{
		switch (flash_size)
		{
		case 4096:
			return 0x0A; // S29JL032
		case 8192:
			return 0x10; // S29GL064S
		default:
			return 0xFF;
		}
	}
	case 0x1E:
	{
		switch (flash_size)
		{
		case 4096:
			return S29JL032_TOP ? 0x01 : 0x00; // S29JL032: 0x00 = bottom boot block | 0x01 = top boot block
		case 8192:
			return S29GL064S_TOP ? 0x01 : 0x00; // S29GL064S: 0x00 = bottom boot block | 0x01 = top boot block
		default:
			return 0xFF;
		}
	}
	default:
		return 0xFF;
	}
}

uint8 FASTCALL RainbowFlashChrID(uint32 A)
{
	return RainbowFlashID(CHIP_TYPE_CHR, A);
}

void RainbowFlashIDEnter(uint8 chip)
{
	switch (chip)
	{
	case CHIP_TYPE_PRG:
		flash_id[chip] = 1;
		break;
	case CHIP_TYPE_CHR:
		if (CHR_FLASHROM == NULL)
			return;
		if (flash_id[chip])
			return;
		flash_id[chip] = 1;
		FFCEUX_PPURead = RainbowFlashChrID;
		break;
	default:
		return;
	}
}

void RainbowFlashIDExit(uint8 chip)
{
	switch (chip)
	{
	case CHIP_TYPE_PRG:
		flash_id[chip] = 0;
		break;
	case CHIP_TYPE_CHR:
		if (!flash_id[chip])
			return;
		flash_id[chip] = 0;
		FFCEUX_PPURead = RainbowPPURead;
		break;
	default:
		return;
	}
}

void RainbowFlash(uint8 chip, uint32 flash_addr, uint8 V)
{

	uint32 command_addr = flash_addr & 0x0FFF;
	uint8 *FLASHROM;
	uint32 FLASHROMSIZE;

	enum
	{
		flash_mode_READY = 0,
		flash_mode_COMMAND,
		flash_mode_UNLOCK_BYPASS,
		flash_mode_BYTE_WRITE,
		flash_mode_ERASE,
	};

	if (chip == CHIP_TYPE_PRG)
	{
		FLASHROM = PRG_FLASHROM;
		FLASHROMSIZE = PRGSIZE;
	}
	else if (chip == CHIP_TYPE_CHR)
	{
		FLASHROM = CHR_FLASHROM;
		FLASHROMSIZE = CHRSIZE;
	}
	else
		return;

	if (!FLASHROM)
		return;

	switch (flash_mode[chip])
	{
	default:
	case flash_mode_READY:
		if (command_addr == 0x0AAA && V == 0xAA)
		{
			flash_mode[chip] = flash_mode_COMMAND;
			flash_sequence[chip] = 0;
		}
		else if (V == 0xF0)
		{
			RainbowFlashIDExit(chip);
		}
		break;
	case flash_mode_COMMAND:
		if (flash_sequence[chip] == 0)
		{
			if (command_addr == 0x0555 && V == 0x55)
			{
				flash_sequence[chip] = 1;
			}
			else
			{
				flash_mode[chip] = flash_mode_READY;
			}
		}
		else if (flash_sequence[chip] == 1)
		{
			if (command_addr == 0x0AAA)
			{
				flash_sequence[chip] = 0;
				switch (V)
				{
				default:
					flash_mode[chip] = flash_mode_READY;
					break;
				case 0x20:
					flash_mode[chip] = flash_mode_UNLOCK_BYPASS;
					break;
				case 0xA0:
					flash_mode[chip] = flash_mode_BYTE_WRITE;
					break;
				case 0x80:
					flash_mode[chip] = flash_mode_ERASE;
					break;
				case 0x90:
					RainbowFlashIDEnter(chip);
					flash_mode[chip] = flash_mode_READY;
					break;
				case 0xF0:
					RainbowFlashIDExit(chip);
					flash_mode[chip] = flash_mode_READY;
					break;
				}
			}
			else
				flash_mode[chip] = flash_mode_READY;
		}
		else
			flash_mode[chip] = flash_mode_READY; // should be unreachable
		break;
	case flash_mode_UNLOCK_BYPASS:
		if (flash_sequence[chip] == 0)
		{
			switch (V)
			{
			case 0xA0:
				flash_sequence[chip] = 1;
				break;
			case 0x90:
				flash_sequence[chip] = 2;
				break;
			}
		}
		else if (flash_sequence[chip] == 1)
		{
			flash_sequence[chip] = 0;
			if (FLASHROM[flash_addr] == 0xFF)
				FLASHROM[flash_addr] &= V;
		}
		else if (flash_sequence[chip] == 2)
		{
			if (V == 0x00)
			{
				flash_sequence[chip] = 0;
				flash_mode[chip] = flash_mode_READY;
			}
		}
		break;
	case flash_mode_BYTE_WRITE:
		if (FLASHROM[flash_addr] == 0xFF)
			FLASHROM[flash_addr] &= V;
		flash_mode[chip] = flash_mode_READY;
		break;
	case flash_mode_ERASE:
		if (flash_sequence[chip] == 0)
		{
			if (command_addr == 0x0AAA && V == 0xAA)
				flash_sequence[chip] = 1;
			else
				flash_mode[chip] = flash_mode_READY;
		}
		else if (flash_sequence[chip] == 1)
		{
			if (command_addr == 0x0555 && V == 0x55)
				flash_sequence[chip] = 2;
			else
				flash_mode[chip] = flash_mode_READY;
		}
		else if (flash_sequence[chip] == 2)
		{
			if (command_addr == 0x0AAA && V == 0x10) // erase chip
			{
				memset(FLASHROM, 0xFF, FLASHROMSIZE);
			}
			else if (V == 0x30) // erase sectors
			{
				uint32 sector_offset = flash_addr & ~0xFFFFu;
				const uint32 sector_index = sector_offset >> 16;
				uint8 sector_size = 64;
				switch (FLASHROMSIZE / 1024)
				{
				case 1024: // S29AL008
					if (S29AL008_TOP && sector_index == 15)
					{
						if (flash_addr >= 0xF0000 && flash_addr <= 0xF7FFF)
						{
							sector_offset = 0xF0000;
							sector_size = 32;
						}
						else if (flash_addr >= 0xF8000 && flash_addr <= 0xF9FFF)
						{
							sector_offset = 0xF8000;
							sector_size = 8;
						}
						else if (flash_addr >= 0xFA000 && flash_addr <= 0xFBFFF)
						{
							sector_offset = 0xFA000;
							sector_size = 8;
						}
						else if (flash_addr >= 0xFC000 && flash_addr <= 0xFFFFF)
						{
							sector_offset = 0xFC000;
							sector_size = 16;
						}
					}
					else if (!S29AL008_TOP && sector_index == 0)
					{
						if (flash_addr >= 0x00000 && flash_addr <= 0x03FFF)
						{
							sector_offset = 0x00000;
							sector_size = 16;
						}
						else if (flash_addr >= 0x04000 && flash_addr <= 0x05FFF)
						{
							sector_offset = 0x04000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x06000 && flash_addr <= 0x07FFF)
						{
							sector_offset = 0x06000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x08000 && flash_addr <= 0x0FFFF)
						{
							sector_offset = 0x08000;
							sector_size = 32;
						}
					}
					break;
				case 2048: // S29AL016
					if (S29AL016_TOP && sector_index == 31)
					{
						if (flash_addr >= 0x1F0000 && flash_addr <= 0x1F7FFF)
						{
							sector_offset = 0x1F0000;
							sector_size = 32;
						}
						else if (flash_addr >= 0x1F8000 && flash_addr <= 0x1F9FFF)
						{
							sector_offset = 0x1F8000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x1FA000 && flash_addr <= 0x1FBFFF)
						{
							sector_offset = 0x1FA000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x1FC000 && flash_addr <= 0x1FFFFF)
						{
							sector_offset = 0x1FC000;
							sector_size = 16;
						}
					}
					else if (!S29AL016_TOP && sector_index == 0)
					{
						if (flash_addr >= 0x00000 && flash_addr <= 0x03FFF)
						{
							sector_offset = 0x00000;
							sector_size = 16;
						}
						else if (flash_addr >= 0x04000 && flash_addr <= 0x05FFF)
						{
							sector_offset = 0x04000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x06000 && flash_addr <= 0x07FFF)
						{
							sector_offset = 0x06000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x08000 && flash_addr <= 0x0FFFF)
						{
							sector_offset = 0x08000;
							sector_size = 32;
						}
					}
					break;
				case 4096: // S29JL032
					if (S29JL032_TOP && sector_index == 63)
					{
						if (flash_addr >= 0x3F0000 && flash_addr <= 0x3F1FFF)
						{
							sector_offset = 0x3F0000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x3F2000 && flash_addr <= 0x3F3FFF)
						{
							sector_offset = 0x3F2000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x3F4000 && flash_addr <= 0x3F5FFF)
						{
							sector_offset = 0x3F4000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x3F6000 && flash_addr <= 0x3F7FFF)
						{
							sector_offset = 0x3F6000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x3F8000 && flash_addr <= 0x3F9FFF)
						{
							sector_offset = 0x3F8000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x3FA000 && flash_addr <= 0x3FBFFF)
						{
							sector_offset = 0x3FA000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x3FC000 && flash_addr <= 0x3FDFFF)
						{
							sector_offset = 0x3FC000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x3FE000 && flash_addr <= 0x3FFFFF)
						{
							sector_offset = 0x3FE000;
							sector_size = 8;
						}
					}
					else if (!S29JL032_TOP && sector_index == 0)
					{
						if (flash_addr >= 0x000000 && flash_addr <= 0x001FFF)
						{
							sector_offset = 0x000000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x002000 && flash_addr <= 0x003FFF)
						{
							sector_offset = 0x002000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x004000 && flash_addr <= 0x005FFF)
						{
							sector_offset = 0x004000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x006000 && flash_addr <= 0x007FFF)
						{
							sector_offset = 0x006000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x008000 && flash_addr <= 0x009FFF)
						{
							sector_offset = 0x008000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x00A000 && flash_addr <= 0x00BFFF)
						{
							sector_offset = 0x00A000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x00C000 && flash_addr <= 0x00DFFF)
						{
							sector_offset = 0x00C000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x00E000 && flash_addr <= 0x00FFFF)
						{
							sector_offset = 0x00E000;
							sector_size = 8;
						}
					}
					break;
				case 8192: // S29GL064S
					if (!S29GL064S_TOP && sector_index == 0)
					{
						if (flash_addr >= 0x000000 && flash_addr <= 0x001FFF)
						{
							sector_offset = 0x000000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x002000 && flash_addr <= 0x003FFF)
						{
							sector_offset = 0x002000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x004000 && flash_addr <= 0x005FFF)
						{
							sector_offset = 0x004000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x006000 && flash_addr <= 0x007FFF)
						{
							sector_offset = 0x006000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x008000 && flash_addr <= 0x009FFF)
						{
							sector_offset = 0x008000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x00A000 && flash_addr <= 0x00BFFF)
						{
							sector_offset = 0x00A000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x00C000 && flash_addr <= 0x00DFFF)
						{
							sector_offset = 0x00C000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x00E000 && flash_addr <= 0x00FFFF)
						{
							sector_offset = 0x00E000;
							sector_size = 8;
						}
					}
					else if (S29GL064S_TOP && sector_index == 127)
					{
						if (flash_addr >= 0x7F0000 && flash_addr <= 0x7F1FFF)
						{
							sector_offset = 0x7F0000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x7F2000 && flash_addr <= 0x7F3FFF)
						{
							sector_offset = 0x7F2000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x7F4000 && flash_addr <= 0x7F5FFF)
						{
							sector_offset = 0x7F4000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x7F6000 && flash_addr <= 0x7F7FFF)
						{
							sector_offset = 0x7F6000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x7F8000 && flash_addr <= 0x7F9FFF)
						{
							sector_offset = 0x7F8000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x7FA000 && flash_addr <= 0x7FBFFF)
						{
							sector_offset = 0x7FA000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x7FC000 && flash_addr <= 0x7FDFFF)
						{
							sector_offset = 0x7FC000;
							sector_size = 8;
						}
						else if (flash_addr >= 0x7FE000 && flash_addr <= 0x7FFFFF)
						{
							sector_offset = 0x7FE000;
							sector_size = 8;
						}
					}
					break;
				}
				if (sector_offset < FLASHROMSIZE)
					memset(FLASHROM + sector_offset, 0xFF, std::min(1024u * sector_size, FLASHROMSIZE - sector_offset));
			}
			flash_mode[chip] = flash_mode_READY;
		}
		else
			flash_mode[chip] = flash_mode_READY; // should be unreachable
		break;
	}
}

static DECLFW(RNBW_0x6000Wr)
{
	if (A < 0x6000 || A > 0xFFFF)
		return;

	const PRGMapping mapping = ResolvePRGMapping(A);
	if (mapping.chip != PRG_ROM_CHIP)
	{
		CartBW(A, V);
		return;
	}

	// Wrap at the same flash capacity used by SetupCartPRGMapping.
	const uint32 flash_addr = (mapping.bank * mapping.size + (A - mapping.base)) % PRGSIZE;
	RainbowFlash(CHIP_TYPE_PRG, flash_addr, V);
}

static void RainbowPPUWrite(uint32 A, uint8 V)
{
	if (A < 0x2000 && chr_chip == CHR_CHIP_ROM && CHR_FLASHROM && chr_mode <= CHR_MODE_4)
	{
		const uint32 bank_shift = 13 - chr_mode;
		const uint32 bank_size = 1u << bank_shift;
		// Sync() masks the bank to the 8 MiB CHR address space before cart mirroring.
		const uint32 bank = chr[A >> bank_shift] & (0x7FFFFFu >> bank_shift);
		const uint32 flash_addr = ((bank << bank_shift) | (A & (bank_size - 1))) & (CHRSIZE - 1);
		RainbowFlash(CHIP_TYPE_CHR, flash_addr, V);
	}
	FFCEUX_PPUWrite_Default(A, V);
}

static void RainbowReset(void)
{
	// reset
	reset_step = 0;

	oamSlowPage = 7;
	oamExtPage = 6;
	oamCodeLocked = 0;

	// PRG - 32K banks mapped to first PRG-ROM bank
	prg_rom_mode = PRG_ROM_MODE_0;
	prg_ram_mode = PRG_RAM_MODE_0;
	prg[3] = 0;

	// CHR - 8K banks mapped to first bank of CHR-ROM
	// extended sprite mode disabled
	chr_chip = CHR_CHIP_ROM;
	chr_spr_ext_mode = 0;
	RNBWHackSplitEnable = 0;
	chr_mode = CHR_MODE_0;
	chr[0] = 0;

	// Nametables - CIRAM horizontal mirroring
	RNBWHackNTbank[0] = 0;
	RNBWHackNTbank[1] = 0;
	RNBWHackNTbank[2] = 1;
	RNBWHackNTbank[3] = 1;
	RNBWHackNTcontrol[0] = 0;
	RNBWHackNTcontrol[1] = 0;
	RNBWHackNTcontrol[2] = 0;
	RNBWHackNTcontrol[3] = 0;
	RNBWHackNTbank[4] = 0;
	RNBWHackNTcontrol[4] = 0x80;

	// Scanline IRQ
	S_IRQ_enable = false;
	ResetScanlineTracking();
	S_IRQ_HBlank = false;
	S_IRQ_offset = 135;

	// CPU parity counter
	C_parity_counter = 0;

	// CPU Cycle IRQ
	C_IRQ_enable = false;
	C_IRQ_pending = false;
	C_IRQ_reset = false;
	C_IRQ_IPCM_ack = false;

	// Vector redirection
	nmi_redirection = false;
	irq_redirection = false;

	// Audio Output
	audio_output = 0;
	audio_volume = 0x0F;

	// ESP / WiFi
	esp_enable = false;
	esp_irq_enable = false;
	has_esp_message_received = false;
	esp_message_sent = true;
	// rx_address = 0;
	// tx_address = 0;
	// rx_index = 0;
	UpdateIRQLine();
	Sync();
}

static void RainbowPower(void)
{
	oamSpriteLimit = 0;
	memset(oamCode, 0, sizeof(oamCode));

	// mapper init
	RainbowReset();

	// FCEUPPU_Power installs the same PPUDATA handler at every mirror.
	if (GetReadHandler(0x2007) != RainbowReadPPUData)
	{
		readPPUData = GetReadHandler(0x2007);
		for (int addr = 0x2007; addr < 0x4000; addr += 8)
			SetReadHandler(addr, addr, RainbowReadPPUData);
	}

	SetReadHandler(0x4800, 0xFFFF, RNBW_0x4800Rd);
	SetWriteHandler(0x4800, 0x5FFF, CartBW);

	/*
		if (WRAM)
			FCEU_CheatAddRAM(WRAMSIZE >> 10, 0x6000, WRAM);
		FCEU_CheatAddRAM(FPGA_RAMSIZE >> 10, 0x5000, FPGA_RAM);
		FCEU_CheatAddRAM(0x1800 >> 10, 0x4800, FPGA_RAM);
	*/
	// mapper registers (writes)
	SetWriteHandler(0x4100, 0x47FF, RNBW_0x4100Wr);

	// mapper registers (reads)
	SetReadHandler(0x4100, 0x47FF, RNBW_0x4100Rd);

	// audio expansion (reads)
	SetReadHandler(0x4011, 0x4011, RNBW_0x4011Rd);

	// audio expansion registers (writes)
	SetWriteHandler(0x41A0, 0x41A8, RNBW_ExpAudioWr);

	// self-flashing
	flash_mode[CHIP_TYPE_PRG] = 0;
	flash_mode[CHIP_TYPE_CHR] = 0;
	flash_sequence[CHIP_TYPE_PRG] = 0;
	flash_sequence[CHIP_TYPE_CHR] = 0;
	flash_id[CHIP_TYPE_PRG] = false;
	flash_id[CHIP_TYPE_CHR] = false;
	SetWriteHandler(0x6000, 0xFFFF, RNBW_0x6000Wr);

	// fill WRAM/FPGA_RAM/CHRRAM with random values
	if (WRAM && !RNBWbattery)
		FCEU_MemoryRand(WRAM, WRAMSIZE, false);

	if (FPGA_RAM && !RNBWbattery)
		FCEU_MemoryRand(FPGA_RAM, FPGA_RAMSIZE, false);

	if (CHRRAM && !RNBWbattery)
		FCEU_MemoryRand(CHRRAM, CHRRAMSIZE, false);

	// init FPGA RAM with bootrom CHR data
	for (size_t i = 0; i < 0x1000; i++)
	{
		FPGA_RAM[i] = bootrom_chr[i];
	}

	// ESP firmware
	// Keep images beside the ROM (or its archive), using the ROM's own name.
	const std::string romPath = GameInfo->filename;
	const std::string container = GameInfo->archiveFilename ? GameInfo->archiveFilename : GameInfo->filename;
	const std::string directory = container.substr(0, container.find_last_of("/\\") + 1);
	const std::string filename = romPath.substr(romPath.find_last_of("/\\") + 1);
	esp = new RainbowEsp(directory + filename.substr(0, filename.find_last_of('.')));
}

static void RainbowClose(void)
{
	if (WRAM)
	{
		FCEU_gfree(WRAM);
		WRAM = NULL;
	}

	if (FPGA_RAM)
	{
		FCEU_gfree(FPGA_RAM);
		FPGA_RAM = NULL;
	}

	if (CHRRAM)
	{
		FCEU_gfree(CHRRAM);
		CHRRAM = NULL;
		CHRRAMSIZE = 0;
	}

	if (PRG_FLASHROM)
	{
		FCEU_gfree(PRG_FLASHROM);
		PRG_FLASHROM = NULL;
	}

	if (CHR_FLASHROM)
	{
		FCEU_gfree(CHR_FLASHROM);
		CHR_FLASHROM = NULL;
	}

	if (esp)
	{
		esp_enable = false;
		delete esp;
		esp = NULL;
	}

	RNBWHack = 0;
	RNBWHackNTcontrol[0] = 0;
	RNBWHackNTcontrol[1] = 0;
	RNBWHackNTcontrol[2] = 0;
	RNBWHackNTcontrol[3] = 0;
	RNBWHackNTcontrol[4] = 0;
	RNBWHackVROMPtr = NULL;
	RNBWHackExNTARAMPtr = NULL;
}

static void StateRestore(int version)
{
	if (esp) esp->onStateRestore();
	Sync();
	UpdateIRQLine();
}

// audio expansion

static void DoSQV1(void);
static void DoSQV2(void);
static void DoSawV(void);

static INLINE void DoSQV(int x)
{
	int32 V;
	int32 amp = (((vpsg1[x << 2] & 15) << 8) * 6 / 8) >> 4;
	int32 start, end;

	start = cvbc[x];
	end = (SOUNDTS << 16) / soundtsinc;
	if (end <= start)
		return;
	cvbc[x] = end;

	if ((vpsg1[(x << 2) | 0x2] & 0x80))
	{
		if (vpsg1[x << 2] & 0x80)
		{
			for (V = start; V < end; V++)
			{
				if (audio_output & 0x03)
					Wave[V >> 4] += amp * audio_volume / 15;
				IPCM[x] = amp;
			}
		}
		else
		{
			int32 thresh = (vpsg1[x << 2] >> 4) & 7;
			int32 freq = ((vpsg1[(x << 2) | 0x1] | ((vpsg1[(x << 2) | 0x2] & 15) << 8)) + 1) << 17;
			for (V = start; V < end; V++)
			{
				if (dcount[x] > thresh)
				{
					if (audio_output & 0x03)
						Wave[V >> 4] += amp * audio_volume / 15;
				}
				vcount[x] -= nesincsize;
				while (vcount[x] <= 0)
				{
					vcount[x] += freq;
					dcount[x] = (dcount[x] + 1) & 15;
				}
				IPCM[x] = dcount[x] > thresh ? amp : 0;
			}
		}
	}
	else
	{
		IPCM[x] = 0;
	}
}

static void DoSQV1(void)
{
	DoSQV(0);
}

static void DoSQV2(void)
{
	DoSQV(1);
}

static void DoSawV(void)
{
	int V;
	int32 start, end;

	start = cvbc[2];
	end = (SOUNDTS << 16) / soundtsinc;
	if (end <= start)
		return;
	cvbc[2] = end;

	if (vpsg2[2] & 0x80)
	{
		static int32 saw1phaseacc = 0;
		uint32 freq3;
		static uint8 b3 = 0;
		static int32 phaseacc = 0;
		static uint32 duff = 0;

		freq3 = (vpsg2[1] + ((vpsg2[2] & 15) << 8) + 1);

		for (V = start; V < end; V++)
		{
			saw1phaseacc -= nesincsize;
			if (saw1phaseacc <= 0)
			{
				int32 t;
			rea:
				t = freq3;
				t <<= 18;
				saw1phaseacc += t;
				phaseacc += vpsg2[0] & 0x3F;
				b3++;
				if (b3 == 7)
				{
					b3 = 0;
					phaseacc = 0;
				}
				if (saw1phaseacc <= 0)
					goto rea;
				duff = (((phaseacc >> 3) & 0x1F) << 4) * 6 / 8;
			}
			if (audio_output & 0x03)
				Wave[V >> 4] += duff * audio_volume / 15;
			IPCM[2] = (phaseacc >> 3) & 0x1F;
		}
	}
	else
	{
		IPCM[2] = 0;
	}
}

static INLINE void DoSQVHQ(int x)
{
	int volume = vpsg1[x << 2] & 15;
	int duty = (vpsg1[x << 2] >> 4) & 7;
	bool ignore_duty = vpsg1[x << 2] & 0x80;
	int freq_lo = vpsg1[(x << 2) | 0x1];
	int freq_hi = vpsg1[(x << 2) | 0x2] & 15;
	bool enable = vpsg1[(x << 2) | 0x2] & 0x80;

	int32 V;
	int32 amp = (volume << 8) * 6 / 8;

	if (enable)
	{
		if (ignore_duty)
		{
			for (V = cvbc[x]; V < (int)SOUNDTS; V++)
			{
				if (audio_output & 0x03)
					WaveHi[V] += amp * audio_volume / 15;
				IPCM[x] = volume;
			}
		}
		else
		{
			int32 thresh = duty;
			for (V = cvbc[x]; V < (int)SOUNDTS; V++)
			{
				if (dcount[x] > thresh)
				{
					if (audio_output & 0x03)
						WaveHi[V] += amp * audio_volume / 15;
				}
				vcount[x]--;
				if (vcount[x] <= 0)
				{
					vcount[x] = (freq_lo | (freq_hi << 8)) + 1;
					dcount[x] = (dcount[x] + 1) & 15;
				}
				IPCM[x] = dcount[x] > thresh ? volume : 0;
			}
		}
	}
	else
	{
		IPCM[x] = 0;
	}
	cvbc[x] = SOUNDTS;

	return;
}

static void DoSQV1HQ(void)
{
	DoSQVHQ(0);
}

static void DoSQV2HQ(void)
{
	DoSQVHQ(1);
}

static void DoSawVHQ(void)
{
	static uint8 b3 = 0;
	static int32 phaseacc = 0;
	int32 V;

	if (vpsg2[2] & 0x80)
	{
		for (V = cvbc[2]; V < (int)SOUNDTS; V++)
		{
			IPCM[2] = (phaseacc >> 3) & 0x1F;
			if (audio_output & 0x03)
				WaveHi[V] += ((((phaseacc >> 3) & 0x1F) << 8) * 6 / 8) * audio_volume / 15;
			vcount[2]--;
			if (vcount[2] <= 0)
			{
				vcount[2] = (vpsg2[1] + ((vpsg2[2] & 15) << 8) + 1) << 1;
				phaseacc += vpsg2[0] & 0x3F;
				b3++;
				if (b3 == 7)
				{
					b3 = 0;
					phaseacc = 0;
				}
			}
		}
	}
	else
	{
		IPCM[2] = 0;
	}
	cvbc[2] = SOUNDTS;
}

void RainbowSound(int Count)
{
	int x;

	DoSQV1();
	DoSQV2();
	DoSawV();
	for (x = 0; x < 3; x++)
		cvbc[x] = Count;
}

void RainbowSoundHQ(void)
{
	DoSQV1HQ();
	DoSQV2HQ();
	DoSawVHQ();
}

void RainbowSyncHQ(int32 ts)
{
	int x;
	for (x = 0; x < 3; x++)
		cvbc[x] = ts;
}

static void RainbowESI(void)
{
	GameExpSound.RChange = RainbowESI;
	GameExpSound.Fill = RainbowSound;
	GameExpSound.HiFill = RainbowSoundHQ;
	GameExpSound.HiSync = RainbowSyncHQ;

	memset(cvbc, 0, sizeof(cvbc));
	memset(vcount, 0, sizeof(vcount));
	memset(dcount, 0, sizeof(dcount));
	if (FSettings.SndRate)
	{
		if (FSettings.soundq >= 1)
		{
			sfun[0] = DoSQV1HQ;
			sfun[1] = DoSQV2HQ;
			sfun[2] = DoSawVHQ;
		}
		else
		{
			sfun[0] = DoSQV1;
			sfun[1] = DoSQV2;
			sfun[2] = DoSawV;
		}
	}
	else
		memset(sfun, 0, sizeof(sfun));
	AddExState(&SStateRegs, ~0, 0, 0);
}

#if 0
// Let's disable NSF support for now since I don't have an NSF ROM file to test it yet.

// NSF Init

void NSFRainbow_Init(void) {
	RainbowESI();
	SetWriteHandler(0x8000, 0xBFFF, RNBW_ExpAudioWr);
}
#endif

// mapper init

static uint32 RainbowFlashCapacity(uint32 image_size)
{
	uint32 capacity = 1 << 20;
	while (capacity < image_size && capacity < (8 << 20))
	{
		capacity <<= 1;
	}
	return std::max(capacity, image_size);
}

void RAINBOW_Init(CartInfo *info)
{
	info->Power = RainbowPower;
	info->Reset = RainbowReset;
	info->Close = RainbowClose;

	RNBWbattery = info->battery;

	// Approximate an unmapped PPU read with the low byte of its address.
	for (uint32 offset = 0; offset < sizeof(openBusNT); ++offset)
		openBusNT[offset] = static_cast<uint8>(offset);

	// WRAM
	const uint32 wram_size = info->wram_size + info->battery_wram_size;
	if (wram_size != 0)
	{
		if (wram_size > 0x80000)
		{
			WRAMSIZE = 0x80000; // maximum is 512KiB
		}
		else if (wram_size < 0x8000)
		{
			WRAMSIZE = 0x8000; // minimum is 32Kib
		}
		else
		{
			WRAMSIZE = wram_size & 0xF8000; // we need this to match the hardware as close as possible
		}

		if (WRAMSIZE != 0)
		{
			WRAM = (uint8 *)FCEU_gmalloc(WRAMSIZE);
			SetupCartPRGMapping(PRG_RAM_CHIP, WRAM, WRAMSIZE, 1);
			AddExState(WRAM, WRAMSIZE, 0, "WRAM");
			info->wram_size = WRAMSIZE;

			if (RNBWbattery)
			{
				info->addSaveGameBuf(WRAM, WRAMSIZE);
			}
		}
		else
		{
			info->wram_size = 0;
		}
	}

	// FPGA_RAM
	FPGA_RAM = (uint8 *)FCEU_gmalloc(FPGA_RAMSIZE);
	SetupCartPRGMapping(FPGA_RAM_CHIP, FPGA_RAM, FPGA_RAMSIZE, 1);
	SetupCartCHRMapping(FPGA_RAM_CHIP, FPGA_RAM, FPGA_RAMSIZE, 1);
	AddExState(FPGA_RAM, FPGA_RAMSIZE, 0, "FPGA_RAM");
	if (info->battery)
	{
		info->addSaveGameBuf(FPGA_RAM, FPGA_RAMSIZE);
	}

	// PRG
	const uint32 prg_image_size = ROM_size * 16u * 1024u;
	PRGSIZE = RainbowFlashCapacity(prg_image_size);
	PRG_FLASHROM = (uint8 *)FCEU_gmalloc(PRGSIZE);
	memcpy(PRG_FLASHROM, ROM, prg_image_size);
	memset(PRG_FLASHROM + prg_image_size, 0xFF, PRGSIZE - prg_image_size);
	SetupCartPRGMapping(PRG_ROM_CHIP, PRG_FLASHROM, PRGSIZE, 0);
	AddExState(PRG_FLASHROM, prg_image_size, 0, "PFROM");
	if (info->battery)
		info->addSaveGameBuf(PRG_FLASHROM, prg_image_size);

	// CHR-RAM
	if (info->vram_size > 0 || info->battery_vram_size > 0)
	{
		CHRRAMSIZE = (info->vram_size > 0 ? info->vram_size : 0) + (info->battery_vram_size > 0 ? info->battery_vram_size : 0);

		CHRRAM = (uint8 *)FCEU_gmalloc(CHRRAMSIZE);
		SetupCartCHRMapping(CHR_RAM_CHIP, CHRRAM, CHRRAMSIZE, 1);
		AddExState(CHRRAM, CHRRAMSIZE, 0, "CRAM");
	}

	// CHR
	const uint32 chr_image_size = VROM_size * 8u * 1024u;
	// A window can select a missing CHR source even when the other chip exists.
	if (!chr_image_size || !CHRRAM)
		for (uint32 offset = 0; offset < sizeof(openBusCHR); ++offset)
			openBusCHR[offset] = static_cast<uint8>(offset);

	CHRSIZE = 0;
	if (chr_image_size != 0)
	{
		CHRSIZE = RainbowFlashCapacity(chr_image_size);
		CHR_FLASHROM = (uint8 *)FCEU_gmalloc(CHRSIZE);
		memcpy(CHR_FLASHROM, VROM, chr_image_size);
		memset(CHR_FLASHROM + chr_image_size, 0xFF, CHRSIZE - chr_image_size);
		SetupCartCHRMapping(CHR_ROM_CHIP, CHR_FLASHROM, CHRSIZE, 0);
		AddExState(CHR_FLASHROM, chr_image_size, 0, "CFROM");
		if (info->battery)
			info->addSaveGameBuf(CHR_FLASHROM, chr_image_size);
	}
	else
	{
		// Keep the full pattern-table window readable when the CHR-ROM is absent.
		SetupCartCHRMapping(CHR_ROM_CHIP, openBusCHR, sizeof(openBusCHR), 0);
	}

	// Append the extra flash space after the legacy save buffers. Keep the
	// original state fields too, so older saves can still load their ROM data.
	if (PRGSIZE > prg_image_size)
	{
		AddExState(PRG_FLASHROM + prg_image_size, PRGSIZE - prg_image_size, 0, "PFEX");
		if (info->battery)
			info->addSaveGameBuf(PRG_FLASHROM + prg_image_size, PRGSIZE - prg_image_size);
	}
	if (CHRSIZE > chr_image_size)
	{
		AddExState(CHR_FLASHROM + chr_image_size, CHRSIZE - chr_image_size, 0, "CFEX");
		if (info->battery)
			info->addSaveGameBuf(CHR_FLASHROM + chr_image_size, CHRSIZE - chr_image_size);
	}

	// CIRAM as CHR
	SetupCartCHRMapping(CIRAM_CHIP, NTARAM, sizeof(NTARAM), 1);

	FFCEUX_PPURead = RainbowPPURead;
	FFCEUX_PPUWrite = RainbowPPUWrite;

	// GameHBIRQHook = Rainbowhb;
	MapIRQHook = RainbowIRQ;
	RNBWHack = 1;
	RNBWHackNTcontrol[0] = 0;
	RNBWHackNTcontrol[1] = 0;
	RNBWHackNTcontrol[2] = 0;
	RNBWHackNTcontrol[3] = 0;
	RNBWHackVROMPtr = FPGA_RAM;
	RNBWHackVROMMask = FPGA_RAMSIZE - 1;
	RNBWHackExNTARAMPtr = FPGA_RAM;
	RainbowESI();
	GameStateRestore = StateRestore;

	AddExState(&FlashRegs, ~0, 0, 0);
	AddExState(&RainbowStateRegs, ~0, 0, 0);
}

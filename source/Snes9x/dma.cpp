#include "copyright.h"

// Define this to convert S9xGet/SetByte/Word into faster versions
// that do not do any check for CPU.InDMA
//
#define _IN_DMA_CPP_

#include "snes9x.h"
#include "core_hot.h"

#include "memmap.h"
#include "ppu.h"
#include "cpuexec.h"
#include "missing.h"
#include "dma.h"
#include "apu.h"
#include "gfx.h"
#include "sa1.h"
#include "spc7110.h"
#include "sdd1emu.h"
#include "msu1.h"
#include "../vram_dma.h"
#include "../oam_dma.h"
#include "probecore.h"

#ifdef PROBE_DMA_PERF
// measurement probe (issue #79 item 3): ticks and bytes of every DMA into
// VRAM, split by whether the transfer fits the planned linear fast path
// (mode 1 -> $2118, A-bus +1, word increment 1, increment on $2119, no
// address remap). Reported per 60 frames from the platform's frame loop.
#include <3ds.h>
#include "../3dslog.h"
u64 g_probeFlushTicks[2]; uint32 g_probeFlushCalls[2];
int g_probeDmaClass = -1; u64 g_probeRenderTicksByClass[7]; uint32 s_dmaProbeNoop[7];
static u64 s_dmaProbeTicks[7];   // 0 = fast-eligible, 1 = other VRAM, 2 = OAM vblank, 3 = CGRAM vblank, 4 = rest, 5 = OAM visible, 6 = CGRAM visible
static uint32 s_dmaProbeBytes[7], s_dmaProbeCount[7];
void dma3dsProbeFrame()
{
	static int frames = 0;
	if (++frames < 60) return;
	frames = 0;
	static const char *names[7] = { "vram-linear", "vram-other", "oam-vbl", "cgram-vbl", "rest", "oam-vis", "cgram-vis" };
	char line[320]; int n = snprintf(line, sizeof(line), "[perf][dma] 60 frames:");
	for (int i = 0; i < 7; i++)
		n += snprintf(line + n, sizeof(line) - n, " %s n=%u bytes=%u us=%llu |", names[i],
			(unsigned)s_dmaProbeCount[i], (unsigned)s_dmaProbeBytes[i], (unsigned long long)(s_dmaProbeTicks[i] * 1000000 / SYSCLOCK_ARM11));
	log3dsWrite("%s", line);
	n = snprintf(line, sizeof(line), "[perf][dma] section-render us inside each class:");
	for (int i = 0; i < 7; i++)
		n += snprintf(line + n, sizeof(line) - n, " %s=%llu(noop-dma/oam-word %u)", names[i], (unsigned long long)(g_probeRenderTicksByClass[i] * 1000000 / SYSCLOCK_ARM11), (unsigned)s_dmaProbeNoop[i]);
	log3dsWrite("%s", line);
	for (int i = 0; i < 7; i++) { g_probeRenderTicksByClass[i] = 0; s_dmaProbeNoop[i] = 0; }
	log3dsWrite("[perf][dma] in-DMA flushes: section renders n=%u us=%llu | deferred drains n=%u us=%llu",
		(unsigned)g_probeFlushCalls[0], (unsigned long long)(g_probeFlushTicks[0] * 1000000 / SYSCLOCK_ARM11),
		(unsigned)g_probeFlushCalls[1], (unsigned long long)(g_probeFlushTicks[1] * 1000000 / SYSCLOCK_ARM11));
	g_probeFlushTicks[0] = g_probeFlushTicks[1] = 0; g_probeFlushCalls[0] = g_probeFlushCalls[1] = 0;
	{ extern uint32 g_probeRenderCalls[3];
	  log3dsWrite("[perf][dma] section renders total n=%u empty=%u via-drain=%u", (unsigned)g_probeRenderCalls[0], (unsigned)g_probeRenderCalls[1], (unsigned)g_probeRenderCalls[2]);
	  g_probeRenderCalls[0] = g_probeRenderCalls[1] = g_probeRenderCalls[2] = 0; }
	for (int i = 0; i < 7; i++) { s_dmaProbeTicks[i] = 0; s_dmaProbeBytes[i] = 0; s_dmaProbeCount[i] = 0; }
}
#endif



uint8 buffer[0x10000];


extern int HDMA_ModeByteCounts [8];
extern uint8 *HDMAMemPointers [8];
extern uint8 *HDMABasePointers [8];

// #define SETA010_HDMA_FROM_CART

#ifdef SETA010_HDMA_FROM_CART
uint32 HDMARawPointers[8];	// Cart address space pointer
#endif



uint32 S9xComputeDMABasePointer(uint8 bank, uint16 address, uint8 **base, uint16 *p)
{
	// Checks if the source address points to SRAM,
	// if so we compute the 'base'' and 'p'' a little differently,
	// since SRAM is not entirely linear.
	//
	uint32 finalAddress = (bank << 16) + address;
	uint8 *GetAddress = Memory.Map [(finalAddress >> MEMMAP_SHIFT) & MEMMAP_MASK];
	
	*base = GetBasePointer (finalAddress);
	*p = finalAddress & 0xffff;
	
	// Bug fix: Here we recompute the 'base' and 'p' for the SRAM
	// locations. This fixes some of the SMW hacks and makes 
	// texts readable. But the problem with DMA-ing from source 
	// address across multiple banks still exists. 
	//
	if ((uint32) GetAddress == CMemory::MAP_LOROM_SRAM)
	{
		*base = Memory.SRAM + ((((finalAddress&0xFF0000)>>1)|(finalAddress&0x7FFF)) & Memory.SRAMMask);
		*p = 0;
	}
	else if ((uint32) GetAddress == CMemory::MAP_HIROM_SRAM)
	{
		*base = Memory.SRAM + 
				((((finalAddress & 0x7fff) - 0x6000 +
				((finalAddress & 0xf0000) >> 3)) & Memory.SRAMMask));
		*p = 0;
	}
	return (uint32)GetAddress;
}

// See vram_dma.h: a plain linear VRAM upload whose bytes VRAM already
// holds changes nothing the renderer can see, so the section flush before
// it is skipped. Special-chip and MSU-1 sources take the generic path.
static bool S9xVramDmaRewritesSameBytes (SDMA *d, int inc, int count)
{
	unsigned int off;
	if (Settings.SA1 || Settings.SDD1 || Settings.SPC7110) return false;
	if (!vram_dma_linear_span(!d->TransferDirection, d->BAddress, d->TransferMode, inc,
		PPU.VMA.FullGraphicCount, PPU.VMA.Increment, PPU.VMA.High != 0, PPU.VMA.Address, (unsigned)count, &off))
		return false;
	if (Settings.MSU1 && msu1_is_dma_source ((uint8_t) d->ABank, (uint16_t) d->AAddress, (bool) d->AAddressFixed))
		return false;
	uint8 *base = 0; uint16 p = 0;
	uint32 memmap = S9xComputeDMABasePointer (d->ABank, d->AAddress, &base, &p);
	if (!base || memmap == CMemory::MAP_HIROM_SRAM || memmap == CMemory::MAP_LOROM_SRAM) return false;
	if ((uint32) p + (uint32) count > 0x10000) return false;
	return memcmp (base + p, Memory.VRAM + off, (size_t) count) == 0;
}

/**********************************************************************************************/
/* S9xDoDMA()                                                                                   */
/* This function preforms the general dma transfer                                            */
/**********************************************************************************************/

void S9xDoDMA (uint8 Channel)
{
    uint8 Work;
	
    if (Channel > 7 || CPU.InDMA)
		return;
    CORE_PROF_SCOPE(CORE_PH_DMA);
    PROBE_CORE_SCOPE(dmaTicks);
		
    CPU.InDMA = TRUE;
    bool8 in_sa1_dma = FALSE;
    uint8 *in_sdd1_dma = NULL;
	uint8 *spc7110_dma=NULL;
	bool s7_wrap=false;
    SDMA *d = &DMA[Channel];
	

    int count = d->TransferBytes;
	
    if (count == 0)
		count = 0x10000;
	
    int inc = d->AAddressFixed ? 0 : (!d->AAddressDecrement ? 1 : -1);
	bool vramSameBytes = false;   // set at the flush decision below
#ifdef PROBE_DMA_PERF
	int probeClass = 4;
	bool probeVis = CPU.V_Counter >= 1 && CPU.V_Counter <= 224;
	if (!d->TransferDirection && d->BAddress == 0x04) probeClass = probeVis ? 5 : 2;
	if (!d->TransferDirection && d->BAddress == 0x22) probeClass = probeVis ? 6 : 3;
	if (!d->TransferDirection && (d->BAddress == 0x18 || d->BAddress == 0x19))
		probeClass = (d->BAddress == 0x18 && d->TransferMode == 1 && inc == 1 && !PPU.VMA.FullGraphicCount
			&& PPU.VMA.Increment == 1 && PPU.VMA.High) ? 0 : 1;
	u64 probeT0 = svcGetSystemTick();
	uint32 probeBytes = (uint32)count;
	g_probeDmaClass = probeClass;
	if (probeClass == 0 && !in_sa1_dma && !in_sdd1_dma && !spc7110_dma) {
		uint8 *pb = 0; uint16 pp; S9xComputeDMABasePointer(d->ABank, d->AAddress, &pb, &pp);
		uint32 va = (PPU.VMA.Address << 1) & 0xFFFF;
		if (pb && va + count <= 0x10000 && (uint32)pp + count <= 0x10000 && memcmp(pb + pp, Memory.VRAM + va, count) == 0)
			s_dmaProbeNoop[0]++;
	}
#endif
	
	if((d->ABank==0x7E||d->ABank==0x7F)&&d->BAddress==0x80)
	{
		d->AAddress+= d->TransferBytes;
		//does an invalid DMA actually take time?
		// I'd say yes, since 'invalid' is probably just the WRAM chip
		// not being able to read and write itself at the same time
		CPU.Cycles+=(d->TransferBytes+1)*SLOW_ONE_CYCLE;
		S9xUpdateAPUTimer();
		goto update_address;
	}
    
	// Can't disable FLUSH_REDRAW. Otherwise this causes Mickey & Donald 3 sprites
	// to screw up!
	//
	// A linear VRAM upload whose bytes VRAM already holds (Zelda's area
	// loader re-sends ~1400 of them per second, Mario Kart ~80): no flush
	// and, below, no per-byte write loop - only the addresses advance.
	switch (d->BAddress)
    {
    case 0x18:
    case 0x19:
		vramSameBytes = S9xVramDmaRewritesSameBytes(d, inc, count);
#ifdef PROBE_SECTION_LOG
		{ extern int g_probeFlushAddr; g_probeFlushAddr = 0x1000; }
#endif
		if (IPPU.RenderThisFrame && !vramSameBytes)
			FLUSH_REDRAW ();
#ifdef PROBE_DMA_PERF
		else if (IPPU.RenderThisFrame && IPPU.PreviousLine != IPPU.CurrentLine) s_dmaProbeNoop[1]++;   // a flush that would have rendered, skipped
#endif
		break;
    }

	// MSU-1 FMV: a sizeable VRAM upload that starts inside the visible frame
	// will be half-drawn by the per-section renderer (blink / placeholder
	// tiles). Mark the frame so the platform can hold the previous image.
	// Threshold skips legit small mid-frame effects; vblank uploads (V>=225)
	// and non-MSU games never trip it.
	if (Settings.MSU1 && !d->TransferDirection
		&& CPU.V_Counter >= 1 && CPU.V_Counter <= 224
		&& (((d->BAddress == 0x18 || d->BAddress == 0x19) && count >= 256)
		 || (d->BAddress == 0x22 && count >= 32)))
	{
		msu1_mark_frame_torn();
	}

	// MSU-1: DMA with a fixed A-bus source in $2000-$2007 (e.g. $2001 -> VRAM).
	// The generic path below resolves the A-address through memory-map base
	// pointers, which do not exist for register space. The data port gets a
	// bulk fread per span; other ports keep the per-byte register path. The
	// B-bus follows the transfer-mode write pattern (FMV uses mode 1).
	if (Settings.MSU1 && !d->TransferDirection &&
		msu1_is_dma_source ((uint8_t) d->ABank, (uint16_t) d->AAddress, (bool) d->AAddressFixed))
	{
		if ((d->AAddress & 0x7) == 1)
		{
			// FMV streams VRAM via transfer mode 1 ($2118/$2119): use the same
			// inline register macros as the generic fast path below — a full
			// S9xSetPPU dispatch per byte costs ~300K calls/s at video rates.
			bool vramPairs = (d->BAddress == 0x18)
			              && (d->TransferMode == 1 || d->TransferMode == 5);
	#ifndef CORRECT_VRAM_READS
			if (vramPairs)
				IPPU.FirstVRAMRead = TRUE;
	#endif
			uint8 span[512];
			int done = 0;
			while (done < count)
			{
				int chunk = count - done;
				if (chunk > (int) sizeof(span)) chunk = (int) sizeof(span);
				uint32 got = msu1_read_data_bulk (MSU1, span, (uint32) chunk);
				if ((int) got < chunk)
					memset (span + got, 0, chunk - got);   // past-EOF reads are 0x00
				if (vramPairs)
				{
					// chunk starts on even parity (512-byte chunks), so pairs
					// stay aligned; a trailing odd byte goes to $2118 like the
					// generic path's count==1 case.
					int i = 0;
					if (!PPU.VMA.FullGraphicCount)
					{
						while (i + 1 < chunk)
						{
							Work = span[i];     REGISTER_2118_linear(Work);
							Work = span[i + 1]; REGISTER_2119_linear(Work);
							i += 2;
						}
						if (i < chunk) { Work = span[i]; REGISTER_2118_linear(Work); }
					}
					else
					{
						while (i + 1 < chunk)
						{
							Work = span[i];     REGISTER_2118_tile(Work);
							Work = span[i + 1]; REGISTER_2119_tile(Work);
							i += 2;
						}
						if (i < chunk) { Work = span[i]; REGISTER_2118_tile(Work); }
					}
				}
				else
				{
					for (int i = 0; i < chunk; i++)
						S9xSetPPU (span[i], 0x2100 + d->BAddress +
						           msu1_dma_b_offset ((uint8) d->TransferMode, (uint32) (done + i)));
				}
				done += chunk;
			}
		}
		else
		{
			for (int i = 0; i < count; i++)
			{
				Work = S9xMSU1ReadPort ((uint8) (d->AAddress & 0x7));
				S9xSetPPU (Work, 0x2100 + d->BAddress +
				           msu1_dma_b_offset ((uint8) d->TransferMode, (uint32) i));
			}
		}
		CPU.Cycles += (count + 1) * SLOW_ONE_CYCLE;
		S9xUpdateAPUTimer();
		goto update_address;
	}

    if (Settings.SDD1)
    {
		if (d->AAddressFixed && Memory.FillRAM [0x4801] > 0)
		{
			// Hacky support for pre-decompressed S-DD1 data
			inc = !d->AAddressDecrement ? 1 : -1;

			uint8* in_ptr=GetBasePointer(((d->ABank << 16) | d->AAddress));
			if (in_ptr)
			{
				in_ptr+=d->AAddress;

				SDD1_decompress(buffer,in_ptr,d->TransferBytes);
				in_sdd1_dma=buffer;
			}
		}

		Memory.FillRAM [0x4801] = 0;
    }
	if(Settings.SPC7110 && (d->AAddress==0x4800 || d->ABank==0x50))
	{
		//uint32 i,j;
		//i=(s7r.reg4805|(s7r.reg4806<<8));
	
		//i*=s7r.AlignBy;
		//i+=s7r.bank50Internal;
		//i%=DECOMP_BUFFER_SIZE;
		//j=0;

		spc7110_dma = &s7r.bank50[0];
		for (int c = 0; c < count; c++)
			s7r.bank50[c] = decomp.read();
		/*if((i+d->TransferBytes)<DECOMP_BUFFER_SIZE)
		{
			spc7110_dma=&s7r.bank50[i];
		}
		else
		{
			spc7110_dma=new uint8[d->TransferBytes];
			j=DECOMP_BUFFER_SIZE-i;
			memcpy(spc7110_dma, &s7r.bank50[i], j);
			memcpy(&spc7110_dma[j],s7r.bank50,d->TransferBytes-j);
			s7_wrap=true;
		}*/
		int icount = s7r.reg4809|(s7r.reg480A<<8);
		icount -= count;
		s7r.reg4809 = 0x00ff&icount;
		s7r.reg480A = (0xff00&icount)>>8;

		//s7r.bank50Internal+=d->TransferBytes;
		//s7r.bank50Internal%=DECOMP_BUFFER_SIZE;
		inc=1;
		d->AAddress-=count;		// shouldn't this be += count?
	}
    if (d->BAddress == 0x18 && SA1.in_char_dma && (d->ABank & 0xf0) == 0x40)
    {
		// Perform packed bitmap to PPU character format conversion on the
		// data before transmitting it to V-RAM via-DMA.
		int num_chars = 1 << ((Memory.FillRAM [0x2231] >> 2) & 7);
		int depth = (Memory.FillRAM [0x2231] & 3) == 0 ? 8 :
		(Memory.FillRAM [0x2231] & 3) == 1 ? 4 : 2;
		
		int bytes_per_char = 8 * depth;
		int bytes_per_line = depth * num_chars;
		int char_line_bytes = bytes_per_char * num_chars;
		uint32 addr = (d->AAddress / char_line_bytes) * char_line_bytes;
		uint8 *base = GetBasePointer ((d->ABank << 16) + addr) + addr;
		uint8 *buffer = &Memory.ROM [CMemory::MAX_ROM_SIZE - 0x10000];
		uint8 *p = buffer;
		uint32 inc = char_line_bytes - (d->AAddress % char_line_bytes);
		uint32 char_count = inc / bytes_per_char;
		
		in_sa1_dma = TRUE;
		
		//printf ("%08x,", base); fflush (stdout);
		//printf ("depth = %d, count = %d, bytes_per_char = %d, bytes_per_line = %d, num_chars = %d, char_line_bytes = %d\n",
		//depth, count, bytes_per_char, bytes_per_line, num_chars, char_line_bytes);
		int i;
		
		switch (depth)
		{
		case 2:
			for (i = 0; i < count; i += inc, base += char_line_bytes, 
				inc = char_line_bytes, char_count = num_chars)
			{
				uint8 *line = base + (num_chars - char_count) * 2;
				for (uint32 j = 0; j < char_count && p - buffer < count; 
				j++, line += 2)
				{
					uint8 *q = line;
					for (int l = 0; l < 8; l++, q += bytes_per_line)
					{
						for (int b = 0; b < 2; b++)
						{
							uint8 r = *(q + b);
							*(p + 0) = (*(p + 0) << 1) | ((r >> 0) & 1);
							*(p + 1) = (*(p + 1) << 1) | ((r >> 1) & 1);
							*(p + 0) = (*(p + 0) << 1) | ((r >> 2) & 1);
							*(p + 1) = (*(p + 1) << 1) | ((r >> 3) & 1);
							*(p + 0) = (*(p + 0) << 1) | ((r >> 4) & 1);
							*(p + 1) = (*(p + 1) << 1) | ((r >> 5) & 1);
							*(p + 0) = (*(p + 0) << 1) | ((r >> 6) & 1);
							*(p + 1) = (*(p + 1) << 1) | ((r >> 7) & 1);
						}
						p += 2;
					}
				}
			}
			break;
		case 4:
			for (i = 0; i < count; i += inc, base += char_line_bytes, 
				inc = char_line_bytes, char_count = num_chars)
			{
				uint8 *line = base + (num_chars - char_count) * 4;
				for (uint32 j = 0; j < char_count && p - buffer < count; 
				j++, line += 4)
				{
					uint8 *q = line;
					for (int l = 0; l < 8; l++, q += bytes_per_line)
					{
						for (int b = 0; b < 4; b++)
						{
							uint8 r = *(q + b);
							*(p +  0) = (*(p +  0) << 1) | ((r >> 0) & 1);
							*(p +  1) = (*(p +  1) << 1) | ((r >> 1) & 1);
							*(p + 16) = (*(p + 16) << 1) | ((r >> 2) & 1);
							*(p + 17) = (*(p + 17) << 1) | ((r >> 3) & 1);
							*(p +  0) = (*(p +  0) << 1) | ((r >> 4) & 1);
							*(p +  1) = (*(p +  1) << 1) | ((r >> 5) & 1);
							*(p + 16) = (*(p + 16) << 1) | ((r >> 6) & 1);
							*(p + 17) = (*(p + 17) << 1) | ((r >> 7) & 1);
						}
						p += 2;
					}
					p += 32 - 16;
				}
			}
			break;
		case 8:
			for (i = 0; i < count; i += inc, base += char_line_bytes, 
				inc = char_line_bytes, char_count = num_chars)
			{
				uint8 *line = base + (num_chars - char_count) * 8;
				for (uint32 j = 0; j < char_count && p - buffer < count; 
				j++, line += 8)
				{
					uint8 *q = line;
					for (int l = 0; l < 8; l++, q += bytes_per_line)
					{
						for (int b = 0; b < 8; b++)
						{
							uint8 r = *(q + b);
							*(p +  0) = (*(p +  0) << 1) | ((r >> 0) & 1);
							*(p +  1) = (*(p +  1) << 1) | ((r >> 1) & 1);
							*(p + 16) = (*(p + 16) << 1) | ((r >> 2) & 1);
							*(p + 17) = (*(p + 17) << 1) | ((r >> 3) & 1);
							*(p + 32) = (*(p + 32) << 1) | ((r >> 4) & 1);
							*(p + 33) = (*(p + 33) << 1) | ((r >> 5) & 1);
							*(p + 48) = (*(p + 48) << 1) | ((r >> 6) & 1);
							*(p + 49) = (*(p + 49) << 1) | ((r >> 7) & 1);
						}
						p += 2;
					}
					p += 64 - 16;
				}
			}
			break;
		}
    }
	
#ifdef DEBUGGER
    if (Settings.TraceDMA)
    {
		sprintf (String, "DMA[%d]: %s Mode: %d 0x%02X%04X->0x21%02X Bytes: %d (%s) V-Line:%ld",
			Channel, d->TransferDirection ? "read" : "write",
			d->TransferMode, d->ABank, d->AAddress,
			d->BAddress, d->TransferBytes,
			d->AAddressFixed ? "fixed" :
		(d->AAddressDecrement ? "dec" : "inc"),
			CPU.V_Counter);
		if (d->BAddress == 0x18 || d->BAddress == 0x19 || d->BAddress == 0x39 || d->BAddress == 0x3a)
			sprintf (String, "%s VRAM: %04X (%d,%d) %s", String,
				PPU.VMA.Address,
				PPU.VMA.Increment, PPU.VMA.FullGraphicCount,
				PPU.VMA.High ? "word" : "byte");

		else
			if (d->BAddress == 0x22 || d->BAddress == 0x3b)
			
				sprintf (String, "%s CGRAM: %02X (%x)", String, PPU.CGADD,
					PPU.CGFLIP);			
			else
				if (d->BAddress == 0x04 || d->BAddress == 0x38)
					sprintf (String, "%s OBJADDR: %04X", String, PPU.OAMAddr);
				S9xMessage (S9X_TRACE, S9X_DMA_TRACE, String);
    }
#endif
	
    if (!d->TransferDirection)
    {
		/* XXX: DMA is potentially broken here for cases where we DMA across
		 * XXX: memmap boundries. A possible solution would be to re-call
		 * XXX: GetBasePointer whenever we cross a boundry, and when
		 * XXX: GetBasePointer returns (0) to take the 'slow path' and use
		 * XXX: S9xGetByte instead of *base. GetBasePointer() would want to
		 * XXX: return (0) for MAP_PPU and whatever else is a register range
		 * XXX: rather than a RAM/ROM block, and we'd want to detect MAP_PPU
		 * XXX: (or specifically, Address Bus B addresses $2100-$21FF in
		 * XXX: banks $00-$3F) specially and treat it as MAP_NONE (since
		 * XXX: PPU->PPU transfers don't work).
		 */

		//reflects extra cycle used by DMA
		CPU.Cycles += SLOW_ONE_CYCLE * (count+1);
		S9xUpdateAPUTimer();

		/*
		uint8 *base = GetBasePointer ((d->ABank << 16) + d->AAddress);
		uint16 p = d->AAddress;
		*/
		
		// Bug fix: Here we recompute the 'base' and 'p' for the SRAM
		// locations. This fixes some of the SMW hacks and makes 
		// texts readable. But the problem with DMA-ing from source 
		// address across multiple banks still exists. 
		//
		uint8 *base = 0;
		uint16 p;
		uint32 memmap = S9xComputeDMABasePointer(d->ABank, d->AAddress, &base, &p);
		uint16 tAAddress = d->AAddress;

		if (!base)
			base = Memory.ROM;
		
		if (in_sa1_dma)
		{
			base = &Memory.ROM [CMemory::MAX_ROM_SIZE - 0x10000];
			p = 0;
		}
		
		if (in_sdd1_dma)
		{
			base = in_sdd1_dma;
			p = 0;
		}
		if(spc7110_dma)
		{
			base=spc7110_dma;
			p = 0;
		}
		if (inc > 0)
			d->AAddress += count;
		else
		{
			if (inc < 0)
				d->AAddress -= count;
		}

		if (memmap != CMemory::MAP_HIROM_SRAM && memmap != CMemory::MAP_LOROM_SRAM)
		{
			#define UPDATEBASEPOINTER()
			
			// fast version 
			if (d->TransferMode == 0 || d->TransferMode == 2 || d->TransferMode == 6)
			{
				switch (d->BAddress)
				{
				case 0x04:
				{
					// Word path over the low table (see oam_dma.h): compare
					// each source word, flush and apply only what differs,
					// leave the register state as the byte path would.
					unsigned int wordBytes = (inc == 1) ? oam_dma_word_bytes(PPU.OAMAddr, PPU.OAMFlip, (unsigned) count, PPU.OAMPriorityRotation != 0) : 0;
					if (wordBytes > 0 && (uint32) p + wordBytes <= 0x10000)
					{
#ifdef PROBE_DMA_PERF
						s_dmaProbeNoop[2]++;
#endif
						const uint8 *src = base + p;
						for (unsigned int i = 0; i < wordBytes; i += 2)
						{
							const uint8 lo = src[i], hi = src[i + 1];
							const int addr = PPU.OAMAddr << 1;
							if (lo != PPU.OAMData [addr] || hi != PPU.OAMData [addr + 1])
							{
#ifdef PROBE_SECTION_LOG
								{ extern int g_probeFlushAddr; g_probeFlushAddr = 0x2104; }
#endif
								FLUSH_REDRAW ();
								S9xOamWriteLowWord (addr, lo, hi);
							}
							++PPU.OAMAddr;
						}
						PPU.OAMWriteRegister = src[wordBytes - 2] | (src[wordBytes - 1] << 8);
						Memory.FillRAM [0x2104] = src[wordBytes - 1];
						p += wordBytes;
						count -= (int) wordBytes;
					}
					while (count > 0)
					{
						Work = *(base + p);
						REGISTER_2104(Work);
						p += inc;
						CHECK_SOUND();
						UPDATEBASEPOINTER();
						--count;
					}
					break;
				}
				case 0x18:
	#ifndef CORRECT_VRAM_READS
					IPPU.FirstVRAMRead = TRUE;
	#endif
					if (!PPU.VMA.FullGraphicCount)
					{
						do
						{
							Work = *(base + p);
							REGISTER_2118_linear(Work);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
						} while (--count > 0);
					}
					else
					{
						do
						{
							Work = *(base + p);
							REGISTER_2118_tile(Work);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
						} while (--count > 0);
					}
					break;
				case 0x19:
	#ifndef CORRECT_VRAM_READS
					IPPU.FirstVRAMRead = TRUE;
	#endif
					if (!PPU.VMA.FullGraphicCount)
					{
						do
						{
							Work = *(base + p);
							REGISTER_2119_linear(Work);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
						} while (--count > 0);
					}
					else
					{
						do
						{
							Work = *(base + p);
							REGISTER_2119_tile(Work);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
						} while (--count > 0);
					}
					break;
				case 0x22:
					do
					{
						Work = *(base + p);
						REGISTER_2122(Work);
						p += inc;
						CHECK_SOUND();
						UPDATEBASEPOINTER();
					} while (--count > 0);
					break;
				case 0x80:
					do
					{
						Work = *(base + p);
						REGISTER_2180(Work);
						p += inc;
						CHECK_SOUND();
						UPDATEBASEPOINTER();
					} while (--count > 0);
					break;
				default:
					do
					{
						Work = *(base + p);
						S9xSetPPU (Work, 0x2100 + d->BAddress);
						p += inc;
						CHECK_SOUND();
						UPDATEBASEPOINTER();
					} while (--count > 0);
					break;
				}
			}
			else
			{
				if (d->TransferMode == 1 || d->TransferMode == 5)
				{
					if (d->BAddress == 0x18)
					{
						// Write to V-RAM
	#ifndef CORRECT_VRAM_READS
						IPPU.FirstVRAMRead = TRUE;
	#endif
						if (vramSameBytes)
						{
							// vram_dma_linear_span guarantees word increment 1 on the
							// high byte: a trailing odd byte ($2118) does not advance
							// the address, exactly as the loop would.
							PPU.VMA.Address += (uint32) count >> 1;
						}
						else if (!PPU.VMA.FullGraphicCount)
						{
							while (count > 1)
							{
								Work = *(base + p);
								REGISTER_2118_linear(Work);
								p += inc;
								UPDATEBASEPOINTER();
								
								Work = *(base + p);
								REGISTER_2119_linear(Work);
								p += inc;
								CHECK_SOUND();
								UPDATEBASEPOINTER();
								count -= 2;
							}
							if (count == 1)
							{
								Work = *(base + p);
								REGISTER_2118_linear(Work);
								p += inc;
								UPDATEBASEPOINTER();
							}
						}
						else
						{
							while (count > 1)
							{
								Work = *(base + p);
								REGISTER_2118_tile(Work);
								p += inc;
								UPDATEBASEPOINTER();
								
								Work = *(base + p);
								REGISTER_2119_tile(Work);
								p += inc;
								CHECK_SOUND();
								UPDATEBASEPOINTER();
								count -= 2;
							}
							if (count == 1)
							{
								Work = *(base + p);
								REGISTER_2118_tile(Work);
								p += inc;
								UPDATEBASEPOINTER();
							}
						}
					}
					else
					{
						// DMA mode 1 general case
						while (count > 1)
						{
							Work = *(base + p);
							S9xSetPPU (Work, 0x2100 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
							
							Work = *(base + p);
							S9xSetPPU (Work, 0x2101 + d->BAddress);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
							count -= 2;
						}
						if (count == 1)
						{
							Work = *(base + p);
							S9xSetPPU (Work, 0x2100 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
						}
					}
				}
				else
				{
					if (d->TransferMode == 3 || d->TransferMode == 7)
					{
						do
						{
							Work = *(base + p);
							S9xSetPPU (Work, 0x2100 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
							if (count <= 1)
								break;
							
							Work = *(base + p);
							S9xSetPPU (Work, 0x2100 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
							if (count <= 2)
								break;
							
							Work = *(base + p);
							S9xSetPPU (Work, 0x2101 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
							if (count <= 3)
								break;
							
							Work = *(base + p);
							S9xSetPPU (Work, 0x2101 + d->BAddress);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
							count -= 4;
						} while (count > 0);
					}
					else
					{
						if (d->TransferMode == 4)
						{
							do
							{
								Work = *(base + p);
								S9xSetPPU (Work, 0x2100 + d->BAddress);
								p += inc;
								UPDATEBASEPOINTER();
								if (count <= 1)
									break;
								
								Work = *(base + p);
								S9xSetPPU (Work, 0x2101 + d->BAddress);
								p += inc;
								UPDATEBASEPOINTER();
								if (count <= 2)
									break;
								
								Work = *(base + p);
								S9xSetPPU (Work, 0x2102 + d->BAddress);
								p += inc;
								UPDATEBASEPOINTER();
								if (count <= 3)
									break;
								
								Work = *(base + p);
								S9xSetPPU (Work, 0x2103 + d->BAddress);
								p += inc;
								UPDATEBASEPOINTER();
								CHECK_SOUND();
								count -= 4;
							} while (count > 0);
						}
						else
						{
	#ifdef DEBUGGER
							//	    if (Settings.TraceDMA)
							{
								sprintf (String, "Unknown DMA transfer mode: %d on channel %d\n",
									d->TransferMode, Channel);
								S9xMessage (S9X_TRACE, S9X_DMA_TRACE, String);
							}
	#endif
						}
					}
				}
			}
			// end of fast version

			#undef UPDATEBASEPOINTER
		}
		else
		{
			// Bug fix: Here we do special handling for 
			// source addresses that can wrap to the next bank.
			//
			// In the interests of speed, this piece of code
			// only runs when the source address is in SRAM.
			//
			uint32 bankCounter = 0xfffff;
			if (inc == 1)
				bankCounter = 0x1000 - (tAAddress & 0xfff);
			else if (inc == -1)
				bankCounter = (tAAddress & 0xfff) + 1;
			tAAddress = tAAddress & 0xf000;
			
			#define UPDATEBASEPOINTER() \
				bankCounter--; \
				if (bankCounter == 0) { \
					tAAddress = (tAAddress + inc * 0x1000) & 0xffff; \
					S9xComputeDMABasePointer(d->ABank, tAAddress, &base, &p); \
					bankCounter = 0x1000; \
				}
			
			// slow version
			if (d->TransferMode == 0 || d->TransferMode == 2 || d->TransferMode == 6)
			{
				switch (d->BAddress)
				{
				case 0x04:
					do
					{
						Work = *(base + p);
						REGISTER_2104(Work);
						p += inc;
						CHECK_SOUND();
						UPDATEBASEPOINTER();
					} while (--count > 0);
					break;
				case 0x18:
	#ifndef CORRECT_VRAM_READS
					IPPU.FirstVRAMRead = TRUE;
	#endif
					if (!PPU.VMA.FullGraphicCount)
					{
						do
						{
							Work = *(base + p);
							REGISTER_2118_linear(Work);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
						} while (--count > 0);
					}
					else
					{
						do
						{
							Work = *(base + p);
							REGISTER_2118_tile(Work);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
						} while (--count > 0);
					}
					break;
				case 0x19:
	#ifndef CORRECT_VRAM_READS
					IPPU.FirstVRAMRead = TRUE;
	#endif
					if (!PPU.VMA.FullGraphicCount)
					{
						do
						{
							Work = *(base + p);
							REGISTER_2119_linear(Work);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
						} while (--count > 0);
					}
					else
					{
						do
						{
							Work = *(base + p);
							REGISTER_2119_tile(Work);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
						} while (--count > 0);
					}
					break;
				case 0x22:
					do
					{
						Work = *(base + p);
						REGISTER_2122(Work);
						p += inc;
						CHECK_SOUND();
						UPDATEBASEPOINTER();
					} while (--count > 0);
					break;
				case 0x80:
					do
					{
						Work = *(base + p);
						REGISTER_2180(Work);
						p += inc;
						CHECK_SOUND();
						UPDATEBASEPOINTER();
					} while (--count > 0);
					break;
				default:
					do
					{
						Work = *(base + p);
						S9xSetPPU (Work, 0x2100 + d->BAddress);
						p += inc;
						CHECK_SOUND();
						UPDATEBASEPOINTER();
					} while (--count > 0);
					break;
				}
			}
			else
			{
				if (d->TransferMode == 1 || d->TransferMode == 5)
				{
					if (d->BAddress == 0x18)
					{
						// Write to V-RAM
	#ifndef CORRECT_VRAM_READS
						IPPU.FirstVRAMRead = TRUE;
	#endif
						if (!PPU.VMA.FullGraphicCount)
						{
							while (count > 1)
							{
								Work = *(base + p);
								REGISTER_2118_linear(Work);
								p += inc;
								UPDATEBASEPOINTER();
								
								Work = *(base + p);
								REGISTER_2119_linear(Work);
								p += inc;
								CHECK_SOUND();
								UPDATEBASEPOINTER();
								count -= 2;
							}
							if (count == 1)
							{
								Work = *(base + p);
								REGISTER_2118_linear(Work);
								p += inc;
								UPDATEBASEPOINTER();
							}
						}
						else
						{
							while (count > 1)
							{
								Work = *(base + p);
								REGISTER_2118_tile(Work);
								p += inc;
								UPDATEBASEPOINTER();
								
								Work = *(base + p);
								REGISTER_2119_tile(Work);
								p += inc;
								CHECK_SOUND();
								UPDATEBASEPOINTER();
								count -= 2;
							}
							if (count == 1)
							{
								Work = *(base + p);
								REGISTER_2118_tile(Work);
								p += inc;
								UPDATEBASEPOINTER();
							}
						}
					}
					else
					{
						// DMA mode 1 general case
						while (count > 1)
						{
							Work = *(base + p);
							S9xSetPPU (Work, 0x2100 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
							
							Work = *(base + p);
							S9xSetPPU (Work, 0x2101 + d->BAddress);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
							count -= 2;
						}
						if (count == 1)
						{
							Work = *(base + p);
							S9xSetPPU (Work, 0x2100 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
						}
					}
				}
				else
				{
					if (d->TransferMode == 3 || d->TransferMode == 7)
					{
						do
						{
							Work = *(base + p);
							S9xSetPPU (Work, 0x2100 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
							if (count <= 1)
								break;
							
							Work = *(base + p);
							S9xSetPPU (Work, 0x2100 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
							if (count <= 2)
								break;
							
							Work = *(base + p);
							S9xSetPPU (Work, 0x2101 + d->BAddress);
							p += inc;
							UPDATEBASEPOINTER();
							if (count <= 3)
								break;
							
							Work = *(base + p);
							S9xSetPPU (Work, 0x2101 + d->BAddress);
							p += inc;
							CHECK_SOUND();
							UPDATEBASEPOINTER();
							count -= 4;
						} while (count > 0);
					}
					else
					{
						if (d->TransferMode == 4)
						{
							do
							{
								Work = *(base + p);
								S9xSetPPU (Work, 0x2100 + d->BAddress);
								p += inc;
								UPDATEBASEPOINTER();
								if (count <= 1)
									break;
								
								Work = *(base + p);
								S9xSetPPU (Work, 0x2101 + d->BAddress);
								p += inc;
								UPDATEBASEPOINTER();
								if (count <= 2)
									break;
								
								Work = *(base + p);
								S9xSetPPU (Work, 0x2102 + d->BAddress);
								p += inc;
								UPDATEBASEPOINTER();
								if (count <= 3)
									break;
								
								Work = *(base + p);
								S9xSetPPU (Work, 0x2103 + d->BAddress);
								p += inc;
								UPDATEBASEPOINTER();
								CHECK_SOUND();
								count -= 4;
							} while (count > 0);
						}
						else
						{
	#ifdef DEBUGGER
							//	    if (Settings.TraceDMA)
							{
								sprintf (String, "Unknown DMA transfer mode: %d on channel %d\n",
									d->TransferMode, Channel);
								S9xMessage (S9X_TRACE, S9X_DMA_TRACE, String);
							}
	#endif
						}
					}
				}
			}
			// end of slow version			
		}

    }
    else
    {
		/* XXX: DMA is potentially broken here for cases where the dest is
		 * XXX: in the Address Bus B range. Note that this bad dest may not
		 * XXX: cover the whole range of the DMA though, if we transfer
		 * XXX: 65536 bytes only 256 of them may be Address Bus B.
		 */
		do
		{
			switch (d->TransferMode)
			{
			case 0:
			case 2:
			case 6:
				Work = S9xGetPPU (0x2100 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				--count;
				break;
				
			case 1:
			case 5:
				Work = S9xGetPPU (0x2100 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				if (!--count)
					break;
				
				Work = S9xGetPPU (0x2101 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				count--;
				break;
				
			case 3:
			case 7:
				Work = S9xGetPPU (0x2100 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				if (!--count)
					break;
				
				Work = S9xGetPPU (0x2100 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				if (!--count)
					break;
				
				Work = S9xGetPPU (0x2101 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				if (!--count)
					break;
				
				Work = S9xGetPPU (0x2101 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				count--;
				break;
				
			case 4:
				Work = S9xGetPPU (0x2100 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				if (!--count)
					break;
				
				Work = S9xGetPPU (0x2101 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				if (!--count)
					break;
				
				Work = S9xGetPPU (0x2102 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				if (!--count)
					break;
				
				Work = S9xGetPPU (0x2103 + d->BAddress);
				S9xSetByte (Work, (d->ABank << 16) + d->AAddress);
				d->AAddress += inc;
				count--;
				break;
				
			default:
#ifdef DEBUGGER
				if (1) //Settings.TraceDMA)
				{
					sprintf (String, "Unknown DMA transfer mode: %d on channel %d\n",
						d->TransferMode, Channel);
					S9xMessage (S9X_TRACE, S9X_DMA_TRACE, String);
				}
#endif
				count = 0;
				break;
			}
			CHECK_SOUND();
		} while (count);
    }
    
#ifdef SPC700_C
    IAPU.APUExecuting = Settings.APUEnabled;
	S9xUpdateAPUTimer();
    //APU_EXECUTE ();
#endif
    while (CPU.Cycles > CPU.NextEvent)
		S9xDoHBlankProcessing ();
	S9xUpdateAPUTimer();

	if(Settings.SPC7110&&spc7110_dma)
	{
		if(spc7110_dma&&s7_wrap)
			delete [] spc7110_dma;
	}

update_address:
#ifdef PROBE_DMA_PERF
	s_dmaProbeTicks[probeClass] += svcGetSystemTick() - probeT0;
	s_dmaProbeBytes[probeClass] += probeBytes;
	s_dmaProbeCount[probeClass]++;
	g_probeDmaClass = -1;
#endif
    // Super Punch-Out requires that the A-BUS address be updated after the
    // DMA transfer.
    Memory.FillRAM[0x4302 + (Channel << 4)] = (uint8) d->AAddress;
    Memory.FillRAM[0x4303 + (Channel << 4)] = d->AAddress >> 8;
	
    // Secret of the Mana requires that the DMA bytes transfer count be set to
    // zero when DMA has completed.
    Memory.FillRAM [0x4305 + (Channel << 4)] = 0;
    Memory.FillRAM [0x4306 + (Channel << 4)] = 0;
	
    DMA[Channel].IndirectAddress = 0;
    d->TransferBytes = 0;
    
    CPU.InDMA = FALSE;


}

void S9xStartHDMA ()
{
    if (Settings.DisableHDMA)
		IPPU.HDMA = 0;
    else
		missing.hdma_this_frame = IPPU.HDMA = Memory.FillRAM [0x420c];
	
	//per anomie timing post
	if(IPPU.HDMA!=0)
	{
		CPU.Cycles+=ONE_CYCLE*3;
		//S9xUpdateAPUTimer();
	}
    
	IPPU.HDMAStarted = TRUE;

    for (uint8 i = 0; i < 8; i++)
    {
		if (IPPU.HDMA & (1 << i))
		{
			CPU.Cycles+=SLOW_ONE_CYCLE ;
			//S9xUpdateAPUTimer();
			DMA [i].LineCount = 0;
			DMA [i].FirstLine = TRUE;
			DMA [i].Address = DMA [i].AAddress;
			if(DMA[i].HDMAIndirectAddressing)
			{
				CPU.Cycles+=(SLOW_ONE_CYCLE <<2);
				//S9xUpdateAPUTimer();
			}
			
			//printf ("HDMA ch:%d %x\n", i, DMA [i].Address);			
		}
		HDMAMemPointers [i] = NULL;
#ifdef SETA010_HDMA_FROM_CART
		HDMARawPointers [i] = 0;
#endif
    }
}

#ifdef DEBUGGER
void S9xTraceSoundDSP (const char *s, int i1 = 0, int i2 = 0, int i3 = 0,
					   int i4 = 0, int i5 = 0, int i6 = 0, int i7 = 0);
#endif


CORE_HOT uint8 S9xDoHDMA (uint8 byte)
{
    CORE_PROF_SCOPE(CORE_PH_HDMA);
    PROBE_CORE_SCOPE(hdmaTicks);
    struct SDMA *p = &DMA [0];
    
    int d = 0;

	CPU.InDMA = TRUE;
	IPPU.InHDMA = TRUE;
	CPU.Cycles+=ONE_CYCLE*3;
	//S9xUpdateAPUTimer();
    for (uint8 mask = 1; mask; mask <<= 1, p++, d++)
	{
		if (byte & mask)
		{
			if (!p->LineCount)
			{
				//remember, InDMA is set.
				//Get/Set incur no charges!
				CPU.Cycles+=SLOW_ONE_CYCLE;
				//S9xUpdateAPUTimer();
				uint8 line = S9xGetByte ((p->ABank << 16) + p->Address);
				if (line == 0x80)
				{
					p->Repeat = TRUE;
					p->LineCount = 128;
				}
				else
				{
					p->Repeat = !(line & 0x80);
					p->LineCount = line & 0x7f;
				}

				// Disable H-DMA'ing into V-RAM (register 2118) for Hook
				/* XXX: instead of p->BAddress == 0x18, make S9xSetPPU fail
				 * XXX: writes to $2118/9 when appropriate
				 */
#ifdef SETA010_HDMA_FROM_CART
				if (!p->LineCount)
#else
				if (!p->LineCount || p->BAddress == 0x18)
#endif
				{
					byte &= ~mask;
					p->IndirectAddress += HDMAMemPointers [d] - HDMABasePointers [d];
					Memory.FillRAM [0x4305 + (d << 4)] = (uint8) p->IndirectAddress;
					Memory.FillRAM [0x4306 + (d << 4)] = p->IndirectAddress >> 8;
					continue;
				}

				p->Address++;
				p->FirstLine = 1;
				if (p->HDMAIndirectAddressing)
				{
					p->IndirectBank = Memory.FillRAM [0x4307 + (d << 4)];
					//again, no cycle charges while InDMA is set!
					CPU.Cycles+=SLOW_ONE_CYCLE<<2;
					//S9xUpdateAPUTimer();
					p->IndirectAddress = S9xGetWord ((p->ABank << 16) + p->Address);
					p->Address += 2;
				}
				else
				{
					p->IndirectBank = p->ABank;
					p->IndirectAddress = p->Address;
				}
				HDMABasePointers [d] = HDMAMemPointers [d] = 
					S9xGetMemPointer ((p->IndirectBank << 16) + p->IndirectAddress);
#ifdef SETA010_HDMA_FROM_CART
				HDMARawPointers [d] = (p->IndirectBank << 16) + p->IndirectAddress;
#endif
			}
			else
			{
				CPU.Cycles += SLOW_ONE_CYCLE;
				//S9xUpdateAPUTimer();
			}

			if (!HDMAMemPointers [d])
			{
				if (!p->HDMAIndirectAddressing)
				{
					p->IndirectBank = p->ABank;
					p->IndirectAddress = p->Address;
				}
#ifdef SETA010_HDMA_FROM_CART
				HDMARawPointers [d] = (p->IndirectBank << 16) + p->IndirectAddress;
#endif
				if (!(HDMABasePointers [d] = HDMAMemPointers [d] = 
					  S9xGetMemPointer ((p->IndirectBank << 16) + p->IndirectAddress)))
				{
					/* XXX: Instead of this, goto a slow path that first
					 * XXX: verifies src!=Address Bus B, then uses
					 * XXX: S9xGetByte(). Or make S9xGetByte return OpenBus
					 * XXX: (probably?) for Address Bus B while inDMA.
					 */
					byte &= ~mask;
					continue;
				}
				// Uncommenting the following line breaks Punchout - it starts
				// H-DMA during the frame.
				//p->FirstLine = TRUE;
			}
			if (p->Repeat && !p->FirstLine)
			{
				p->LineCount--;
				continue;
			}

			if (p->BAddress == 0x04){
				if(SNESGameFixes.Uniracers){
					PPU.OAMAddr = 0x10c;
					PPU.OAMFlip=0;
				}
			}

#ifdef DEBUGGER
			if (Settings.TraceSoundDSP && p->FirstLine && 
					p->BAddress >= 0x40 && p->BAddress <= 0x43)
				S9xTraceSoundDSP ("Spooling data!!!\n");
			if (Settings.TraceHDMA && p->FirstLine)
			{
				sprintf (String, "H-DMA[%d] (%d) 0x%02X%04X->0x21%02X %s, Count: %3d, Rep: %s, V-LINE: %3ld %02X%04X",
						p-DMA, p->TransferMode, p->IndirectBank,
						p->IndirectAddress,
						p->BAddress,
						p->HDMAIndirectAddressing ? "ind" : "abs",
						p->LineCount,
						p->Repeat ? "yes" : "no ", CPU.V_Counter,
						p->ABank, p->Address);
				S9xMessage (S9X_TRACE, S9X_HDMA_TRACE, String);
			}
#endif

			switch (p->TransferMode)
			{
				case 0:
					CPU.Cycles += SLOW_ONE_CYCLE;
					//S9xUpdateAPUTimer();
#ifdef SETA010_HDMA_FROM_CART
					S9xSetPPU (S9xGetByte (HDMARawPointers [d]++), 0x2100 + p->BAddress);
					HDMAMemPointers [d]++;
#else
					S9xSetPPU (*HDMAMemPointers [d]++, 0x2100 + p->BAddress);
#endif
					break;
				case 5:
					CPU.Cycles += 2*SLOW_ONE_CYCLE;
					//S9xUpdateAPUTimer();
#ifdef SETA010_HDMA_FROM_CART
					S9xSetPPU (S9xGetByte (HDMARawPointers [d]), 0x2100 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 1), 0x2101 + p->BAddress);
					HDMARawPointers [d] += 2;
#else
					S9xSetPPU (*(HDMAMemPointers [d] + 0), 0x2100 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 1), 0x2101 + p->BAddress);
#endif
					HDMAMemPointers [d] += 2;
					/* fall through */
				case 1:
					CPU.Cycles += 2*SLOW_ONE_CYCLE;
					//S9xUpdateAPUTimer();
#ifdef SETA010_HDMA_FROM_CART
					S9xSetPPU (S9xGetByte (HDMARawPointers [d]), 0x2100 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 1), 0x2101 + p->BAddress);
					HDMARawPointers [d] += 2;
#else
					S9xSetPPU (*(HDMAMemPointers [d] + 0), 0x2100 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 1), 0x2101 + p->BAddress);
#endif
					HDMAMemPointers [d] += 2;
					break;
				case 2:
				case 6:
					CPU.Cycles += 2*SLOW_ONE_CYCLE;
					//S9xUpdateAPUTimer();
#ifdef SETA010_HDMA_FROM_CART
					S9xSetPPU (S9xGetByte (HDMARawPointers [d]), 0x2100 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 1), 0x2100 + p->BAddress);
					HDMARawPointers [d] += 2;
#else
					S9xSetPPU (*(HDMAMemPointers [d] + 0), 0x2100 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 1), 0x2100 + p->BAddress);
#endif
					HDMAMemPointers [d] += 2;
					break;
				case 3:
				case 7:
					CPU.Cycles += 4*SLOW_ONE_CYCLE;
					//S9xUpdateAPUTimer();
#ifdef SETA010_HDMA_FROM_CART
					S9xSetPPU (S9xGetByte (HDMARawPointers [d]), 0x2100 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 1), 0x2100 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 2), 0x2101 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 3), 0x2101 + p->BAddress);
					HDMARawPointers [d] += 4;
#else
					S9xSetPPU (*(HDMAMemPointers [d] + 0), 0x2100 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 1), 0x2100 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 2), 0x2101 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 3), 0x2101 + p->BAddress);
#endif
					HDMAMemPointers [d] += 4;
					break;
				case 4:
					CPU.Cycles += 4*SLOW_ONE_CYCLE;
					//S9xUpdateAPUTimer();
#ifdef SETA010_HDMA_FROM_CART
					S9xSetPPU (S9xGetByte (HDMARawPointers [d]), 0x2100 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 1), 0x2101 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 2), 0x2102 + p->BAddress);
					S9xSetPPU (S9xGetByte (HDMARawPointers [d] + 3), 0x2103 + p->BAddress);
					HDMARawPointers [d] += 4;
#else
					S9xSetPPU (*(HDMAMemPointers [d] + 0), 0x2100 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 1), 0x2101 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 2), 0x2102 + p->BAddress);
					S9xSetPPU (*(HDMAMemPointers [d] + 3), 0x2103 + p->BAddress);
#endif
					HDMAMemPointers [d] += 4;
					break;
			}
			if (!p->HDMAIndirectAddressing)
				p->Address += HDMA_ModeByteCounts [p->TransferMode];
			p->IndirectAddress += HDMA_ModeByteCounts [p->TransferMode];
			/* XXX: Check for p->IndirectAddress crossing a mapping boundry,
			 * XXX: and invalidate HDMAMemPointers[d]
			 */
			p->FirstLine = FALSE;
			p->LineCount--;
		}
	}

	IPPU.InHDMA = FALSE;
	CPU.InDMA=FALSE;
    return (byte);
}

void S9xResetDMA ()
{
    int d;
    for (d = 0; d < 8; d++)
    {
		DMA [d].TransferDirection = FALSE;
		DMA [d].HDMAIndirectAddressing = FALSE;
		DMA [d].AAddressFixed = TRUE;
		DMA [d].AAddressDecrement = FALSE;
		DMA [d].TransferMode = 0xff;
		DMA [d].ABank = 0xff;
		DMA [d].AAddress = 0xffff;
		DMA [d].Address = 0xffff;
		DMA [d].BAddress = 0xff;
		DMA [d].TransferBytes = 0xffff;
    }
    for (int c = 0x4300; c < 0x4380; c += 0x10)
    {
		for (d = c; d < c + 12; d++)
			Memory.FillRAM [d] = 0xff;
		
		Memory.FillRAM [c + 0xf] = 0xff;
    }
}

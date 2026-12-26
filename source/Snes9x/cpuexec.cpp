#include "copyright.h"


#include "snes9x.h"
#include "memmap.h"
#include "cpuops.h"
#include "ppu.h"
#include "cpuexec.h"
#include "debug.h"
#include "snapshot.h"
#include "gfx.h"
#include "missing.h"
#include "apu.h"
#include "dma.h"
#include "fxemu.h"
#include "sa1.h"
#include "spc7110.h"

#include "3dsgpu.h"

#define ARRAY_COUNT(arr) ((size_t) sizeof(arr) / sizeof(arr[0]))

extern struct SSA1 SA1;

#define CPUCYCLES_REGISTERS
#define OPCODE_REGISTERS


#ifdef OPCODE_REGISTERS
register SOpcodes *fastOpcodes asm ("r11");
#endif

#ifdef CPUCYCLES_REGISTERS

register long fastCPUCycles asm ("r10");
register uint8 *fastCPUPC asm ("r9");

#define CPU_Cycles 		fastCPUCycles
#define CPU_PC   		fastCPUPC

#else

#define CPU_Cycles   	CPU.Cycles
#define CPU_PC   		CPU.PC

#endif


uint32 g_idleSkips = 0;
uint32 g_idleSkipCycles = 0;
#include "core_hot.h"
#include "cpuexec-hot.h"
#include "cpuexec-ops.h"
#include "probecore.h"

#ifdef PROBE_CORE_HIST
#define PROBE_CPU_HIST \
	{ \
		const int probeRow = fastOpcodes == S9xOpcodesM1X1 ? 0 : fastOpcodes == S9xOpcodesE1 ? 1 : \
			fastOpcodes == S9xOpcodesM1X0 ? 2 : fastOpcodes == S9xOpcodesM0X0 ? 3 : 4; \
		g_probeCore.ops++; g_probeCore.cpuHist[probeRow][*CPU_PC]++; \
		if (*CPU_PC == 0xF0 && ++g_probeCore.beqHist[(CPU_PC - CPU.PCBase) & 0xFFF] >= g_probeCore.beqMax) \
		{ \
			g_probeCore.beqMax = g_probeCore.beqHist[(CPU_PC - CPU.PCBase) & 0xFFF]; \
			g_probeCore.beqTaken = (ICPU._Zero == 0); \
			g_probeCore.beqFlags = CPU.Flags; \
			g_probeCore.beqPC = ((uint32)Registers.PB << 16) | (uint32)(CPU_PC - CPU.PCBase); \
			for (int probeI = 0; probeI < 8; probeI++) g_probeCore.beqBytes[probeI] = CPU_PC[probeI - 4]; \
			g_probeCore.beqWaitDelta = CPU.WaitAddress ? (s32)(CPU.WaitAddress - CPU_PC) : 0x7fffffff; \
			g_probeCore.beqShutdown = Settings.Shutdown; \
		} \
	}
#define PROBE_CPU_FLAGS \
	{ \
		g_probeCore.flagOps++; \
		if (CPU.Flags & NMI_FLAG) g_probeCore.flagNmi++; \
		else if (!(CPU.Flags & IRQ_PENDING_FLAG)) g_probeCore.flagOther++; \
		else if (CPU.IRQCycleCount != 0) g_probeCore.flagIrqCount++; \
		else if (CheckFlag (IRQ)) g_probeCore.flagIrqMasked++; \
		else g_probeCore.flagIrqTaken++; \
	}
#else
#define PROBE_CPU_HIST
#define PROBE_CPU_FLAGS
#endif

#ifdef PROBE_CORE
// the line event's own time: what it spends in the APU, the PPU and HDMA is
// reported in their own fields
struct SProbeHBlank
{
	u64 t0, apu0, ppu0, hdma0;
	SProbeHBlank() : apu0(g_probeCore.apuTicks), ppu0(g_probeCore.ppuTicks), hdma0(g_probeCore.hdmaTicks) { t0 = svcGetSystemTick(); }
	~SProbeHBlank()
	{
		const u64 all = svcGetSystemTick() - t0;
		const u64 inner = (g_probeCore.apuTicks - apu0) + (g_probeCore.ppuTicks - ppu0) + (g_probeCore.hdmaTicks - hdma0);
		g_probeCore.hbTicks += all > inner ? all - inner : 0;
		g_probeCore.hbCalls++;
	}
};
#endif

inline void __attribute__ ((always_inline)) S9xHandleFlags()
{
	if (CPU.Flags & NMI_FLAG)
	{
		if (--CPU.NMICycleCount == 0)
		{
			CPU.Flags &= ~NMI_FLAG;
			//if (CPU.WaitingForInterrupt)
			//{
			//	CPU.WaitingForInterrupt = FALSE;
			//	CPU_PC++;
			//}
			S9xOpcode_NMI ();
		}
	}	
	
	if (CPU.Flags & IRQ_PENDING_FLAG)
	{
		if (CPU.IRQCycleCount == 0)
		{
			//printf ("CPU.IRQActive:%d\n", CPU.IRQActive);
			//if (CPU.WaitingForInterrupt)
			//{
			//	CPU.WaitingForInterrupt = FALSE;
			//	CPU_PC++;
			//} 

			// Rightfully, CPU.IRQActive will be non zero if CPU.Flags & IRQ_PENDING_FLAG
			// is non-zero, so there is a small area of optimization here.
			//
			//if (CPU.IRQActive/* && !Settings.DisableIRQ*/)
			{
				if (!CheckFlag (IRQ))
				{
					S9xOpcode_IRQ ();
				}
			}
			//else		
			//	CPU.Flags &= ~IRQ_PENDING_FLAG;
		}
		else
		{
			// Since we don't have to check CPU.WaitingForInterrupt,
			// just go ahead and decrement the counter. At the very most
			// the IRQ will not jump to the handler if the IRQ flag is set.
			//
			//if(--CPU.IRQCycleCount==0 && CheckFlag (IRQ))
			//	CPU.IRQCycleCount=1;
			CPU.IRQCycleCount--;
		}
	}	
}


CORE_HOT void S9xDoHBlankProcessingWithRegisters()
{
	CpuSaveFastRegisters();
	S9xDoHBlankProcessing();
	CpuLoadFastRegisters();	
}


// Doing the HBlank check before Adding MemSpeed seems to improve performance,
// but hopefully we do not break any timing problems...
//
//	printf ("PC:%x A:%x X:%x Y:%x OP:%x\n", CPU_PC - CPU.PCBase, Registers.A.W, Registers.X.W, Registers.Y.W, *CPU_PC); 
/*
	if (CPU_PC - CPU.PCBase == 0xd9ff) GPU3DS.enableDebug = true; \
	if (GPU3DS.enableDebug) \
	{ \
		printf ("PC :%x OP:%x%2x%2x%2x HV:%d,%d\n   A%04x X%04x Y%04x 2140:%02x\n", CPU_PC - CPU.PCBase, *CPU_PC, *(CPU_PC + 1), *(CPU_PC + 2), *(CPU_PC + 3), (int)CPU_Cycles, (int)CPU.V_Counter, Registers.A.W, Registers.X.W, Registers.Y.W, IAPU.RAM [0xf4] );  \
	} \
	if (GPU3DS.enableDebug) \
		goto S9xMainLoop_EndFrame; 

*/


//---------------------------------------------------------------
// For debugging purposes.
//---------------------------------------------------------------
#ifndef DEBUG_CPU

	#define DEBUG_OUTPUT

#else

	char debugLine[500];

/*
	#define DEBUG_OUTPUT \
		if (true) \
		{ \
			CpuSaveFastRegisters(); \
			S9xOPrintLong (debugLine, (uint8) Registers.PB, (uint16) (CPU_PC - CPU.PCBase)); \
			FILE *fp = fopen("cpu.log", "a"); \
			fprintf (fp, "%s\n", debugLine); \
			fclose (fp); \ 
			CpuLoadFastRegisters(); \
			goto S9xMainLoop_EndFrame; \
		} \
*/

		#define DEBUG_OUTPUT \
			if (GPU3DS.enableDebug && !Settings.Paused) \
			{ \
				CpuSaveFastRegisters(); \
				printf ("\n"); \
				S9xOPrint (debugLine, (uint8) Registers.PB, (uint16) (CPU_PC - CPU.PCBase)); \
				printf ("%s", debugLine); \
				CpuLoadFastRegisters(); \
				goto S9xMainLoop_EndFrame; \
			} \

#endif

#ifdef OPCODE_REGISTERS

#define EXECUTE_ONE_OPCODE(SupportSA1) \
	if (CPU_Cycles >= CPU.NextEvent) S9xDoHBlankProcessingWithRegisters(); \
	CPU_Cycles += CPU.MemSpeed; \
	if (!SupportSA1) \
	{ \
		PROBE_CPU_HIST \
		(*fastOpcodes [*CPU_PC++].S9xOpcode) (); \
		if (CPU.Flags) { PROBE_CPU_FLAGS goto S9xMainLoop_HandleFlags; } \
	} \
	else \
	{ \
		(*ICPU.S9xOpcodes [*CPU_PC++].S9xOpcode) (); \
		if (SA1.Executing) \
		{ \
			if (SA1.Flags & IRQ_PENDING_FLAG) S9xSA1CheckIRQ(); \
			(*SA1.S9xOpcodes [*SA1.PC++].S9xOpcode) (); \
			(*SA1.S9xOpcodes [*SA1.PC++].S9xOpcode) (); \
			(*SA1.S9xOpcodes [*SA1.PC++].S9xOpcode) (); \
		} \
		if (CPU.Flags) goto S9xMainLoop_HandleFlags; \
	} \
	DEBUG_OUTPUT

#else

#define EXECUTE_ONE_OPCODE(SupportSA1) \
	if (CPU_Cycles >= CPU.NextEvent) S9xDoHBlankProcessingWithRegisters(); \
	CPU_Cycles += CPU.MemSpeed; \
	(*ICPU.S9xOpcodes [*CPU_PC++].S9xOpcode) (); \
	if (CPU.Flags) goto S9xMainLoop_HandleFlags; 

#endif

// The loop without SA-1: one test per opcode, against CPU.EventLimit
// (cpuexec.h). S9xMainLoop_Slow sorts out which of the two reasons it was.
#ifdef PROBE_CORE_HIST
#define PROBE_EVENT_LIMIT_CHECK \
	{ g_probeCore.limitChecks++; if (CPU.EventLimit != (CPU.Flags ? CPU_EVENT_LIMIT_NOW : CPU.NextEvent)) g_probeCore.limitStale++; }
#else
#define PROBE_EVENT_LIMIT_CHECK
#endif

#define EXECUTE_ONE_OPCODE_TO_LIMIT \
	PROBE_EVENT_LIMIT_CHECK \
	if (CPU_Cycles >= CPU.EventLimit) goto S9xMainLoop_Slow; \
	CPU_Cycles += CPU.MemSpeed; \
	PROBE_CPU_HIST \
	(*fastOpcodes [*CPU_PC++].S9xOpcode) ();

#define EXECUTE_TEN_OPCODES_TO_LIMIT \
	{ \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
		EXECUTE_ONE_OPCODE_TO_LIMIT \
	}

#define EXECUTE_TEN_OPCODES(SupportSA1) \
	{ \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
		EXECUTE_ONE_OPCODE (SupportSA1) \
	}

// New Loop
// The unrolled loop runs faster.
CORE_HOT void S9xMainLoop (void)
{
	asm ("stmfd	sp!, {r8, r9, r10, r11}");

	// For some reason, there seems to be a bug in GCC when
	// reserving global registers + pushing of those registers
	// on the stack (could it be due to some stack buffer overrrun?)
	// prevent registers from getting overwritten.
	// 
	asm ("sub sp, sp, #32");				

	CpuLoadFastRegisters();
	
#ifdef OPCODE_REGISTERS
	fastOpcodes = ICPU.S9xOpcodes;
#endif

	S9xSetEventLimit ();

	// The order this loop has always had: the line event if it is due, an
	// opcode, the flags if any is up, and round again. The straight run
	// does opcodes while neither is the case; S9xMainLoop_Slow does the
	// flags, and S9xMainLoop_Execute the line event and one opcode that is
	// not preceded by the test (a flag can stay up for many opcodes: an
	// IRQ pending behind the I flag).
S9xMainLoop_Execute:
	if (CPU_Cycles >= CPU.NextEvent) S9xDoHBlankProcessingWithRegisters();
	CPU_Cycles += CPU.MemSpeed;
	PROBE_CPU_HIST
	(*fastOpcodes [*CPU_PC++].S9xOpcode) ();

    for (;;)
    {
		EXECUTE_TEN_OPCODES_TO_LIMIT
		EXECUTE_TEN_OPCODES_TO_LIMIT
	} 

S9xMainLoop_Slow:
	if (!CPU.Flags)
		goto S9xMainLoop_Execute;

	PROBE_CPU_FLAGS
	// Bug fix: Removed save/load fast registers.
	S9xHandleFlags(); 
	S9xSetEventLimit ();
	DEBUG_OUTPUT

	if (!(CPU.Flags & SCAN_KEYS_FLAG)) 
		goto S9xMainLoop_Execute;
	goto S9xMainLoop_EndFrame;

    
S9xMainLoop_EndFrame:
	// End of current frame, prepare to return to caller
	//
    Registers.PC = CPU_PC - CPU.PCBase;
    S9xPackStatus ();
    APURegisters.PC = IAPU.PC - IAPU.RAM;
    S9xAPUPackStatus ();
    if (CPU.Flags & SCAN_KEYS_FLAG)
    {
	    S9xSyncSpeed ();
		CPU.Flags &= ~SCAN_KEYS_FLAG;
    }
	
	CpuSaveFastRegisters();

	// For some reason, there seems to be a bug in GCC when
	// reserving global registers + pushing of those registers
	// on the stack (could it be due to some stack buffer overrrun?)
	// prevent registers from getting overwritten.
	// 
	asm ("add sp, sp, #32");

	asm ("ldmfd	sp!, {r8, r9, r10, r11}");
}



// Special loop for SA1 support.
//
void S9xMainLoopWithSA1 (void)
{
	asm ("stmfd	sp!, {r8, r9, r10, r11}");

	// For some reason, there seems to be a bug in GCC when
	// reserving global registers + pushing of those registers
	// on the stack (could it be due to some stack buffer overrrun?)
	// prevent registers from getting overwritten.
	// 
	asm ("sub sp, sp, #32");				

	CpuLoadFastRegisters();

    for (;;)
    {
S9xMainLoop_Execute:
		EXECUTE_TEN_OPCODES (true)
		EXECUTE_TEN_OPCODES (true)
	} 

S9xMainLoop_HandleFlags:
	// Bug fix: Removed save/load fast registers.
	S9xHandleFlags(); 

	DEBUG_OUTPUT
	if (!(CPU.Flags & SCAN_KEYS_FLAG)) 
		goto S9xMainLoop_Execute;
	goto S9xMainLoop_EndFrame;

    
S9xMainLoop_EndFrame:
	// End of current frame, prepare to return to caller
	//
    Registers.PC = CPU_PC - CPU.PCBase;
    S9xPackStatus ();
    APURegisters.PC = IAPU.PC - IAPU.RAM;
    S9xAPUPackStatus ();
    if (CPU.Flags & SCAN_KEYS_FLAG)
    {
	    S9xSyncSpeed ();
		CPU.Flags &= ~SCAN_KEYS_FLAG;
    }
	
	CpuSaveFastRegisters();

	// For some reason, there seems to be a bug in GCC when
	// reserving global registers + pushing of those registers
	// on the stack (could it be due to some stack buffer overrrun?)
	// prevent registers from getting overwritten.
	// 
	asm ("add sp, sp, #32");

	asm ("ldmfd	sp!, {r8, r9, r10, r11}");
}


void S9xSetIRQ (uint32 source)
{
    CPU.IRQActive |= source;
    CPU.Flags |= IRQ_PENDING_FLAG;
    S9xSetEventLimit ();

	// For most games, IRQCycleCount should be set to 3.
	// But for Mighty Morphin Power Rangers Fighting Edition, we
	// must set to 0.
	//
    CPU.IRQCycleCount = SNESGameFixes.IRQCycleCount;


	/*
    if (CPU.WaitingForInterrupt)
    {
		// Force IRQ to trigger immediately after WAI - 
		// Final Fantasy Mystic Quest crashes without this.
		CPU.IRQCycleCount = 0;

		// Bug Fix: Since the order of execution in the MainLoop has shifted, 
		// we can't do a CPU.PC++ here. Otherwise FF Mystic Quest will crash.
		//
		//CPU.WaitingForInterrupt = FALSE;
		//CPU.PC++;
    }*/
}

void S9xClearIRQ (uint32 source)
{
    CLEAR_IRQ_SOURCE (source);
}

int debugFrameCounter = 0;

// where the core's time goes, on one frame in CORE_PROFILE_EVERY (core_profile.h)
CoreProfile g_coreProf = {};

CORE_HOT void S9xDoHBlankProcessing ()
{
	CORE_PROF_SCOPE(CORE_PH_LINE);
#ifdef PROBE_CORE
	SProbeHBlank probeHBlank;
#endif
#ifdef CPU_SHUTDOWN
    CPU.WaitCounter++;
#endif
    switch (CPU.WhichEvent)
    {
		/*-----------------------------------------------------*/
		case HBLANK_START_EVENT:
			if (IPPU.HDMA && CPU.V_Counter <= PPU.ScreenHeight)
				IPPU.HDMA = S9xDoHDMA (IPPU.HDMA);

			break;

		/*-----------------------------------------------------*/
    	case HBLANK_END_EVENT:
			if (Settings.SuperFX)
				S9xSuperFXExec ();
			
			S9xUpdateAPUTimer();
			//APU_EXECUTE();

			static const int addr[] = { 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x31 };

			// the six-entry walk below ran on every scanline; most lines see
			// no $212C-$2131 write at all
			if (IPPU.DeferredRegisterPending)
			{
			IPPU.DeferredRegisterPending = false;

			// Optimization, for a small number of PPU registers,
			// we will trigger the FLUSH_REDRAW here instead of
			// us doing it when the register values change. This is
			// because some games like FF3 and Ace o Nerae changes
			// the registers multiple times in the same scanline,
			// even though the end value is the same by the end of
			// the scanline. But because they modify the registers,
			// the rendering is forced to do a FLUSH_REDRAW.
			//
			// In this optimization, we simply defer the FLUSH_REDRAW
			// until this point here and only when we determine that 
			// at least one of the registers have changed from the
			// value in the previous scanline.
			//
			if (SNESGameFixes.AceONeraeHack)
			{
				for (size_t i = 0; i < ARRAY_COUNT(addr); i++)
				{
					int a = addr[i];
					if (IPPU.DeferredRegisterWrite[a] != 0xff00 &&
						IPPU.DeferredRegisterWrite[a] != Memory.FillRAM[a + 0x2100])
					{
						//printf ("$21%02x = %02x, Window 2126-29: %02x %02x %02x %02x\n", a, IPPU.DeferredRegisterWrite[a], 
						//	Memory.FillRAM[0x2126], Memory.FillRAM[0x2127], Memory.FillRAM[0x2128], Memory.FillRAM[0x2129]);

						if (a == 0x31 &&
							Memory.FillRAM[0x2126] == 0xFF && Memory.FillRAM[0x2127] == 0x00 &&
							Memory.FillRAM[0x2128] == 0xFF && Memory.FillRAM[0x2129] == 0x00)
						{
							Memory.FillRAM[a + 0x2100] = IPPU.DeferredRegisterWrite[a];
							continue;
						}
						DEBUG_FLUSH_REDRAW(a + 0x2100, IPPU.DeferredRegisterWrite[a]);
						FLUSH_REDRAW();
						Memory.FillRAM[a + 0x2100] = IPPU.DeferredRegisterWrite[a];
					}
					IPPU.DeferredRegisterWrite[a] = 0xff00;
				}
			}
			else
			{
				for (size_t i = 0; i < ARRAY_COUNT(addr); i++)
				{
					int a = addr[i];
					if (IPPU.DeferredRegisterWrite[a] != 0xff00 &&
						IPPU.DeferredRegisterWrite[a] != Memory.FillRAM[a + 0x2100])
					{
						DEBUG_FLUSH_REDRAW(a + 0x2100, IPPU.DeferredRegisterWrite[a]);
						FLUSH_REDRAW();
						Memory.FillRAM[a + 0x2100] = IPPU.DeferredRegisterWrite[a];
					}
					IPPU.DeferredRegisterWrite[a] = 0xff00;
				}
			}
			}   // DeferredRegisterPending

			CPU.PrevCycles -= Settings.H_Max;
			CPU.Cycles -= Settings.H_Max;
			IAPU.NextAPUTimerPos -= (Settings.H_Max * 1000L);
			IAPU.NextAPUTimerPosDiv10000 = IAPU.NextAPUTimerPos / 1000;
			if (IAPU.APUExecuting)
			{
				APU.Cycles -= Settings.H_Max;
				// the detector's anchor is a cycle too (unsigned: a stale one may wrap)
				g_apuSleep.det.anchorCycles = (int32) ((uint32) g_apuSleep.det.anchorCycles - (uint32) Settings.H_Max);
		#ifdef MK_APU
				S9xCatchupCount();
		#endif
			}
			else
			{
				APU.Cycles = 0;
				S9xAPUSleepReset ();
			}

			CPU.NextEvent = -1;
			ICPU.Scanline++;

			if (++CPU.V_Counter >= (Settings.PAL ? SNES_MAX_PAL_VCOUNTER : SNES_MAX_NTSC_VCOUNTER))
			{
				CPU.V_Counter = 0;
				Memory.FillRAM[0x213F]^=0x80;
				PPU.RangeTimeOver = 0;
				CPU.NMIActive = FALSE;
				ICPU.Frame++;
				PPU.HVBeamCounterLatched = 0;
				CPU.Flags |= SCAN_KEYS_FLAG;
				S9xStartHDMA ();
			}

			if (PPU.VTimerEnabled && !PPU.HTimerEnabled &&
				CPU.V_Counter == PPU.IRQVBeamPos)
			{
				S9xSetIRQ (PPU_V_BEAM_IRQ_SOURCE);
			}

			// Hack for committing palettes at a specific line.
			//
			if (CPU.V_Counter == SNESGameFixes.PaletteCommitLine)
			{
				S9xUpdateVerticalSectionValue(&IPPU.BackdropColorSections, IPPU.ScreenColors[0]);
				S9xUpdatePalettes();				
			}

			if (CPU.V_Counter == PPU.ScreenHeight + FIRST_VISIBLE_LINE)
			{
#ifdef DEBUG_CPU
				//printf ("debug frame counter: %d\n", debugFrameCounter);
				debugFrameCounter++;
#endif				
				// Start of V-blank
				S9xEndScreenRefresh ();
				IPPU.HDMA = 0;
				// Bits 7 and 6 of $4212 are computed when read in S9xGetPPU.
				missing.dma_this_frame = 0;
				IPPU.MaxBrightness = PPU.Brightness;
				PPU.ForcedBlanking = (Memory.FillRAM [0x2100] >> 7) & 1;

				if(!PPU.ForcedBlanking){
					PPU.OAMAddr = PPU.SavedOAMAddr;
					{
						uint8 tmp = 0;
						if(PPU.OAMPriorityRotation)
							tmp = (PPU.OAMAddr&0xFE)>>1;
						if((PPU.OAMFlip&1) || PPU.FirstSprite!=tmp){
							PPU.FirstSprite=tmp;
							IPPU.OBJChanged=TRUE;
						}
					}
					PPU.OAMFlip = 0;
				}

				Memory.FillRAM[0x4210] = 0x80 |Model->_5A22;
				if (Memory.FillRAM[0x4200] & 0x80)
				{
					CPU.NMIActive = TRUE;
					CPU.Flags |= NMI_FLAG;
					CPU.NMICycleCount = CPU.NMITriggerPoint;
				}

		#ifdef OLD_SNAPSHOT_CODE
				if (CPU.Flags & SAVE_SNAPSHOT_FLAG)
				{
					CPU.Flags &= ~SAVE_SNAPSHOT_FLAG;
					Registers.PC = CPU.PC - CPU.PCBase;
					S9xPackStatus ();
					S9xAPUPackStatus ();
					Snapshot (NULL);
				}
		#endif
			}

			if (CPU.V_Counter == PPU.ScreenHeight + 3)
				S9xUpdateJoypads ();

			if (CPU.V_Counter == FIRST_VISIBLE_LINE)
			{
				Memory.FillRAM[0x4210] = Model->_5A22;
				CPU.Flags &= ~NMI_FLAG;
				S9xStartScreenRefresh ();
			}

			if (CPU.V_Counter >= FIRST_VISIBLE_LINE &&
				CPU.V_Counter < PPU.ScreenHeight + FIRST_VISIBLE_LINE)
			{
				RenderLine (CPU.V_Counter - FIRST_VISIBLE_LINE);
			}
			break;

		/*-----------------------------------------------------*/
		case HTIMER_BEFORE_EVENT:
		case HTIMER_AFTER_EVENT:
			if (PPU.HTimerEnabled &&
				(!PPU.VTimerEnabled || CPU.V_Counter == PPU.IRQVBeamPos))
			{
				S9xSetIRQ (PPU_H_BEAM_IRQ_SOURCE);
			}
			break;

	}
    S9xReschedule ();
}


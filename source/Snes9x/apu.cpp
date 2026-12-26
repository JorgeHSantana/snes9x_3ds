#include "copyright.h"


#include "snes9x.h"
#include "core_hot.h"
#include "spc700.h"
#include "apu.h"
#include "soundux.h"
#include "cpuexec.h"
#include "probecore.h"

/* For note-triggered SPC dump support */
#include "snapshot.h"

extern int32 env_counter_table[32];

#include "3ds.h"
#include "3dsgpu.h"
#include "3dssound.h"
#include "3dsimpl.h"


int spc_is_dumping=0;
int spc_is_dumping_temp;
uint8 spc_dump_dsp[0x100];

// Keep at file scope so S9xResetAPU can clear it on ROM reset
static uint8 DSPKeyOn;
static uint8 DSPKeyOnPrev;

extern int NoiseFreq [32];
#ifdef DEBUGGER
void S9xTraceSoundDSP (const char *s, int i1 = 0, int i2 = 0, int i3 = 0,
					   int i4 = 0, int i5 = 0, int i6 = 0, int i7 = 0);
#endif

bool8 S9xInitAPU ()
{
    IAPU.RAM = (uint8 *) malloc (0x10000);

    if (!IAPU.RAM)
    {
		S9xDeinitAPU ();
		return (FALSE);
    }

	memset(IAPU.RAM, 0, 0x10000);

    return (TRUE);
}

void S9xDeinitAPU ()
{
    if (IAPU.RAM)
    {
		free ((char *) IAPU.RAM);
		IAPU.RAM = NULL;
    }
}


EXTERN_C uint8 APUROM [64];

void S9xResetAPU ()
{

    int i;

    Settings.APUEnabled = Settings.NextAPUEnabled;

	if(Settings.APUEnabled)
		APU.Flags &= ~HALTED_FLAG;

	ZeroMemory(spc_dump_dsp, 0x100);
	ZeroMemory(IAPU.RAM, 0x100);
	memset(IAPU.RAM+0x20, 0xFF, 0x20);
	memset(IAPU.RAM+0x60, 0xFF, 0x20);
	memset(IAPU.RAM+0xA0, 0xFF, 0x20);
	memset(IAPU.RAM+0xE0, 0xFF, 0x20);

	for(i=1;i<256;i++)
	{
		memcpy(IAPU.RAM+(i<<8), IAPU.RAM, 0x100);
	}

    ZeroMemory (APU.OutPorts, 4);
    IAPU.DirectPage = IAPU.RAM;
    memmove (APU.ExtraRAM, &IAPU.RAM [0xffc0], sizeof (APUROM));
    memmove (&IAPU.RAM [0xffc0], APUROM, sizeof (APUROM));
    IAPU.PC = IAPU.RAM + IAPU.RAM [0xfffe] + (IAPU.RAM [0xffff] << 8);
    APU.Cycles = 0;
	APU.OldCycles = -99999999; // For shapshot compatibility
    APURegisters.YA.W = 0;
    APURegisters.X = 0;
    APURegisters.S = 0xef;
    APURegisters.P = 0x02;
    S9xAPUUnpackStatus ();
    APURegisters.PC = 0;
    IAPU.APUExecuting = Settings.APUEnabled;
    S9xAPUSleepReset ();
#ifdef SPC700_SHUTDOWN
    IAPU.WaitAddress1 = NULL;
    IAPU.WaitAddress2 = NULL;
    IAPU.WaitCounter = 0;
#endif
	IAPU.NextAPUTimerPos = 0;
	IAPU.NextAPUTimerPosDiv10000 = 0;
	IAPU.APUTimerCounter = 0;
    APU.ShowROM = TRUE;
    IAPU.RAM [0xf1] = 0x80;

	// Doing this here reduces the possibility of a race condition
	// in the DSP core.
	//		
	IAPU.DSPWriteIndex = 0;
	IAPU.DSPReplayIndex = 0;
	
    for (i = 0; i < 3; i++)
    {
		APU.TimerEnabled [i] = FALSE;
		APU.TimerValueWritten [i] = 0;
		APU.TimerTarget [i] = 0;
		APU.Timer [i] = 0;
    }
    for (int j = 0; j < 0x80; j++)
		APU.DSP [j] = 0;

    IAPU.TwoCycles = IAPU.OneCycle * 2;

    for (i = 0; i < 256; i++)
		APU.S9xAPUCycles [i] = S9xAPUCycleLengths [i] * IAPU.OneCycle;
	
    APU.DSP [APU_ENDX] = 0;
    APU.DSP [APU_KOFF] = 0;
    APU.DSP [APU_KON] = 0;
    APU.DSP [APU_FLG] = APU_MUTE | APU_ECHO_DISABLED;
    APU.KeyedChannels = 0;
    DSPKeyOn = 0;
    DSPKeyOnPrev = 0;

	for (int i = 0; i < 0x80; i++)
		IAPU.DSPCopy[i] = APU.DSP[i];

    S9xResetSound (TRUE);
    S9xSetEchoEnable (0);
}




void S9xSetAPUDSPReplay ()
{
	int32 targetIndex = IAPU.DSPWriteIndex;
	while (IAPU.DSPReplayIndex != targetIndex)
	{
		S9xSetAPUDSP(
			IAPU.DSPWriteBuffer[IAPU.DSPReplayIndex].byte,
			IAPU.DSPWriteBuffer[IAPU.DSPReplayIndex].reg);

		IAPU.DSPReplayIndex = (IAPU.DSPReplayIndex + 1) & (DSPWRITEBUFFERSIZE - 1);
	}
}


void S9xSetAPUDSPLater (uint8 byte)
{
    uint8 reg = IAPU.RAM [0xf2];

	IAPU.DSPWriteBuffer[IAPU.DSPWriteIndex].reg = reg;	
	IAPU.DSPWriteBuffer[IAPU.DSPWriteIndex].byte = byte;	

	IAPU.DSPWriteIndex = (IAPU.DSPWriteIndex + 1) & (DSPWRITEBUFFERSIZE - 1);

	// Bug fix: Once the SPC code has written into the DSP register,
	// we will have to return the same value immediately upon read by the SPC code,
	// despite us queuing to write into our 3DS DSP core later.
	//
	// So this DSPCopy serves exactly that purpose.
	//
	IAPU.DSPCopy[reg] = byte;

	//if (reg == 0x4c ||reg == 0x5c ||reg == 0x6c ||reg == 0x7c)
	//	printf ("D %02x<%02x  APU.PC %04x\n", reg, byte, IAPU.PC - IAPU.RAM);
}


void S9xSetAPUDSP (uint8 byte, uint8 reg)
{
	uint8 &KeyOn = DSPKeyOn;
	uint8 &KeyOnPrev = DSPKeyOnPrev;
	int pitch;

	spc_dump_dsp[reg] = byte;

    switch (reg)
    {
    case APU_FLG:
		if (byte & APU_SOFT_RESET)
		{
			APU.DSP [reg] = APU_MUTE | APU_ECHO_DISABLED | (byte & 0x1f);
			APU.DSP [APU_ENDX] = 0;
			APU.DSP [APU_KOFF] = 0;
			APU.DSP [APU_KON] = 0;
			S9xSetEchoWriteEnable (FALSE);
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] DSP reset\n", ICPU.Scanline);
#endif
			// Kill sound
			S9xResetSound (FALSE);
		}
		else
		{
			S9xSetEchoWriteEnable (!(byte & APU_ECHO_DISABLED));
			if (byte & APU_MUTE)
			{
#ifdef DEBUGGER
				if (Settings.TraceSoundDSP)
					S9xTraceSoundDSP ("[%d] Mute sound\n", ICPU.Scanline);
#endif
				S9xSetSoundMute (TRUE);
			}
			else
				S9xSetSoundMute (FALSE);
			
			SoundData.noise_rate = env_counter_table[byte & 0x1f];
		}
		break;
    case APU_NON:
		if (byte != APU.DSP [APU_NON])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] Noise:", ICPU.Scanline);
#endif
			uint8 mask = 1;
			for (int c = 0; c < 8; c++, mask <<= 1)
			{
				int type;
				if (byte & mask)
				{
					type = SOUND_NOISE;
#ifdef DEBUGGER
					if (Settings.TraceSoundDSP)
					{
						if (APU.DSP [reg] & mask)
							S9xTraceSoundDSP ("%d,", c);
						else
							S9xTraceSoundDSP ("%d(on),", c);
					}
#endif
				}
				else
				{
					type = SOUND_SAMPLE;
#ifdef DEBUGGER
					if (Settings.TraceSoundDSP)
					{
						if (APU.DSP [reg] & mask)
							S9xTraceSoundDSP ("%d(off),", c);
					}
#endif
				}
				S9xSetSoundType (c, type);
			}
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("\n");
#endif
		}
		break;
    case APU_MVOL_LEFT:
		if (byte != APU.DSP [APU_MVOL_LEFT])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] Master volume left:%d\n",
				ICPU.Scanline, (signed char) byte);
#endif
			S9xSetMasterVolume ((signed char) byte,
				(signed char) APU.DSP [APU_MVOL_RIGHT]);
		}
		break;
    case APU_MVOL_RIGHT:
		if (byte != APU.DSP [APU_MVOL_RIGHT])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] Master volume right:%d\n",
				ICPU.Scanline, (signed char) byte);
#endif
			S9xSetMasterVolume ((signed char) APU.DSP [APU_MVOL_LEFT],
				(signed char) byte);
		}
		break;
    case APU_EVOL_LEFT:
		if (byte != APU.DSP [APU_EVOL_LEFT])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] Echo volume left:%d\n",
				ICPU.Scanline, (signed char) byte);
#endif
			S9xSetEchoVolume ((signed char) byte,
				(signed char) APU.DSP [APU_EVOL_RIGHT]);
		}
		break;
    case APU_EVOL_RIGHT:
		if (byte != APU.DSP [APU_EVOL_RIGHT])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] Echo volume right:%d\n",
				ICPU.Scanline, (signed char) byte);
#endif
			S9xSetEchoVolume ((signed char) APU.DSP [APU_EVOL_LEFT],
				(signed char) byte);
		}
		break;
    case APU_ENDX:
#ifdef DEBUGGER
		if (Settings.TraceSoundDSP)
			S9xTraceSoundDSP ("[%d] Reset ENDX\n", ICPU.Scanline);
#endif
		byte = 0;
		break;

    case APU_KOFF:
		//		if (byte)
		{
			uint8 mask = 1;
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] Key off:", ICPU.Scanline);
#endif
			for (int c = 0; c < 8; c++, mask <<= 1)
			{
				if ((byte & mask) != 0)
				{
#ifdef DEBUGGER

					if (Settings.TraceSoundDSP)
						S9xTraceSoundDSP ("%d,", c);
#endif
					if (APU.KeyedChannels & mask)
					{
						{
							KeyOnPrev&=~mask;
							APU.KeyedChannels &= ~mask;
							APU.DSP [APU_KON] &= ~mask;
							//APU.DSP [APU_KOFF] |= mask;
							S9xSetSoundKeyOff (c);
						}
					}
				}
				else if((KeyOnPrev&mask)!=0)
				{
					KeyOnPrev&=~mask;
					APU.KeyedChannels |= mask;
					//APU.DSP [APU_KON] |= mask;
					APU.DSP [APU_KOFF] &= ~mask;
					APU.DSP [APU_ENDX] &= ~mask;
					S9xPlaySample (c);
				}
			}
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("\n");
#endif
		}
		//KeyOnPrev=0;
		APU.DSP [APU_KOFF] = byte;
		return;
    case APU_KON:
		if (spc_is_dumping)
		{
			if (byte & ~spc_is_dumping_temp)
			{
				APURegisters.PC = IAPU.PC - IAPU.RAM;
				S9xAPUPackStatus();
				S9xSPCDump (S9xGetFilenameInc (".spc"));
				spc_is_dumping = 0;
			}
		}
		if (byte)
		{
			uint8 mask = 1;
#ifdef DEBUGGER

			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] Key on:", ICPU.Scanline);
#endif
			for (int c = 0; c < 8; c++, mask <<= 1)
			{
				if ((byte & mask) != 0)
				{
#ifdef DEBUGGER
					if (Settings.TraceSoundDSP)
						S9xTraceSoundDSP ("%d,", c);
#endif
					// Pac-In-Time requires that channels can be key-on
					// regardeless of their current state.
					if((APU.DSP [APU_KOFF] & mask) ==0)
					{
						KeyOnPrev&=~mask;
						APU.KeyedChannels |= mask;
						//APU.DSP [APU_KON] |= mask;
						//APU.DSP [APU_KOFF] &= ~mask;
						APU.DSP [APU_ENDX] &= ~mask;
						S9xPlaySample (c);
					}
					else KeyOn|=mask;
				}
			}
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("\n");
#endif
		}
		spc_is_dumping_temp = byte;
		return;

    case APU_VOL_LEFT + 0x00:
    case APU_VOL_LEFT + 0x10:
    case APU_VOL_LEFT + 0x20:
    case APU_VOL_LEFT + 0x30:
    case APU_VOL_LEFT + 0x40:
    case APU_VOL_LEFT + 0x50:
    case APU_VOL_LEFT + 0x60:
    case APU_VOL_LEFT + 0x70:
		// At Shin Megami Tensei suggestion 6/11/00
		//	if (byte != APU.DSP [reg])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] %d volume left: %d\n",
				ICPU.Scanline, reg>>4, (signed char) byte);
#endif
			S9xSetSoundVolume (reg >> 4, (signed char) byte,
				(signed char) APU.DSP [reg + 1]);
		}
		break;
    case APU_VOL_RIGHT + 0x00:
    case APU_VOL_RIGHT + 0x10:
    case APU_VOL_RIGHT + 0x20:
    case APU_VOL_RIGHT + 0x30:
    case APU_VOL_RIGHT + 0x40:
    case APU_VOL_RIGHT + 0x50:
    case APU_VOL_RIGHT + 0x60:
    case APU_VOL_RIGHT + 0x70:
		// At Shin Megami Tensei suggestion 6/11/00
		//	if (byte != APU.DSP [reg])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] %d volume right: %d\n",
				ICPU.Scanline, reg >>4, (signed char) byte);
#endif
			S9xSetSoundVolume (reg >> 4, (signed char) APU.DSP [reg - 1],
				(signed char) byte);
		}
		break;

    case APU_P_LOW + 0x00:
    case APU_P_LOW + 0x10:
    case APU_P_LOW + 0x20:
    case APU_P_LOW + 0x30:
    case APU_P_LOW + 0x40:
    case APU_P_LOW + 0x50:
    case APU_P_LOW + 0x60:
    case APU_P_LOW + 0x70:
#ifdef DEBUGGER
		if (Settings.TraceSoundDSP)
			S9xTraceSoundDSP ("[%d] %d freq low: %d\n",
			ICPU.Scanline, reg>>4, byte);
#endif
		pitch = (((int)byte + ((int)APU.DSP [reg + 1] << 8)) & FREQUENCY_MASK);
		S9xSetSoundHertz (reg >> 4, pitch * 8);
		//S9xSetSoundHertz (reg >> 4, ((byte + (APU.DSP [reg + 1] << 8)) & FREQUENCY_MASK) * 8);
		break;

    case APU_P_HIGH + 0x00:
    case APU_P_HIGH + 0x10:
    case APU_P_HIGH + 0x20:
    case APU_P_HIGH + 0x30:
    case APU_P_HIGH + 0x40:
    case APU_P_HIGH + 0x50:
    case APU_P_HIGH + 0x60:
    case APU_P_HIGH + 0x70:
#ifdef DEBUGGER
		if (Settings.TraceSoundDSP)
			S9xTraceSoundDSP ("[%d] %d freq high: %d\n",
			ICPU.Scanline, reg>>4, byte);
#endif
		pitch = ((((int)byte << 8) + (int)APU.DSP [reg - 1]) & FREQUENCY_MASK);
		S9xSetSoundHertz (reg >> 4, pitch * 8);
		//S9xSetSoundHertz (reg >> 4, (((byte << 8) + APU.DSP [reg - 1]) & FREQUENCY_MASK) * 8);
		break;

    case APU_SRCN + 0x00:
    case APU_SRCN + 0x10:
    case APU_SRCN + 0x20:
    case APU_SRCN + 0x30:
    case APU_SRCN + 0x40:
    case APU_SRCN + 0x50:
    case APU_SRCN + 0x60:
    case APU_SRCN + 0x70:
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] %d sample number: %d\n",
				ICPU.Scanline, reg>>4, byte);
#endif
		break;

    case APU_ADSR1 + 0x00:
    case APU_ADSR1 + 0x10:
    case APU_ADSR1 + 0x20:
    case APU_ADSR1 + 0x30:
    case APU_ADSR1 + 0x40:
    case APU_ADSR1 + 0x50:
    case APU_ADSR1 + 0x60:
    case APU_ADSR1 + 0x70:
		if (byte != APU.DSP [reg])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] %d adsr1: %02x\n",
				ICPU.Scanline, reg>>4, byte);
#endif
			{
				S9xFixEnvelope (reg >> 4, APU.DSP [reg + 2], byte,
					APU.DSP [reg + 1]);
			}
		}
		break;

    case APU_ADSR2 + 0x00:
    case APU_ADSR2 + 0x10:
    case APU_ADSR2 + 0x20:
    case APU_ADSR2 + 0x30:
    case APU_ADSR2 + 0x40:
    case APU_ADSR2 + 0x50:
    case APU_ADSR2 + 0x60:
    case APU_ADSR2 + 0x70:
		if (byte != APU.DSP [reg])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] %d adsr2: %02x\n",
				ICPU.Scanline, reg>>4, byte);
#endif
			{
				S9xFixEnvelope (reg >> 4, APU.DSP [reg + 1], APU.DSP [reg - 1],
					byte);
			}
		}
		break;

    case APU_GAIN + 0x00:
    case APU_GAIN + 0x10:
    case APU_GAIN + 0x20:
    case APU_GAIN + 0x30:
    case APU_GAIN + 0x40:
    case APU_GAIN + 0x50:
    case APU_GAIN + 0x60:
    case APU_GAIN + 0x70:
		if (byte != APU.DSP [reg])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
				S9xTraceSoundDSP ("[%d] %d gain: %02x\n",
				ICPU.Scanline, reg>>4, byte);
#endif
			{
				S9xFixEnvelope (reg >> 4, byte, APU.DSP [reg - 2],
					APU.DSP [reg - 1]);
			}
		}
		break;

    case APU_ENVX + 0x00:
    case APU_ENVX + 0x10:
    case APU_ENVX + 0x20:
    case APU_ENVX + 0x30:
    case APU_ENVX + 0x40:
    case APU_ENVX + 0x50:
    case APU_ENVX + 0x60:
    case APU_ENVX + 0x70:
		break;

    case APU_OUTX + 0x00:
    case APU_OUTX + 0x10:
    case APU_OUTX + 0x20:
    case APU_OUTX + 0x30:
    case APU_OUTX + 0x40:
    case APU_OUTX + 0x50:
    case APU_OUTX + 0x60:
    case APU_OUTX + 0x70:
		break;

    case APU_DIR:
#ifdef DEBUGGER
		if (Settings.TraceSoundDSP)
			S9xTraceSoundDSP ("[%d] Sample directory to: %02x\n",
			ICPU.Scanline, byte);
#endif
		break;

    case APU_PMON:
		if (byte != APU.DSP [APU_PMON])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
			{
				S9xTraceSoundDSP ("[%d] FreqMod:", ICPU.Scanline);
				uint8 mask = 1;
				for (int c = 0; c < 8; c++, mask <<= 1)
				{
					if (byte & mask)
					{
						if (APU.DSP [reg] & mask)
							S9xTraceSoundDSP ("%d", c);
						else
							S9xTraceSoundDSP ("%d(on),", c);
					}
					else
					{
						if (APU.DSP [reg] & mask)
							S9xTraceSoundDSP ("%d(off),", c);
					}
				}
				S9xTraceSoundDSP ("\n");
			}
#endif
			S9xSetFrequencyModulationEnable (byte);
		}
		break;

    case APU_EON:
		if (byte != APU.DSP [APU_EON])
		{
#ifdef DEBUGGER
			if (Settings.TraceSoundDSP)
			{
				S9xTraceSoundDSP ("[%d] Echo:", ICPU.Scanline);
				uint8 mask = 1;
				for (int c = 0; c < 8; c++, mask <<= 1)
				{
					if (byte & mask)
					{
						if (APU.DSP [reg] & mask)
							S9xTraceSoundDSP ("%d", c);
						else
							S9xTraceSoundDSP ("%d(on),", c);
					}
					else
					{
						if (APU.DSP [reg] & mask)
							S9xTraceSoundDSP ("%d(off),", c);
					}
				}
				S9xTraceSoundDSP ("\n");
			}
#endif
			S9xSetEchoEnable (byte);
		}
		break;

    case APU_EFB:
		S9xSetEchoFeedback ((signed char) byte);
		break;

    case APU_ESA:
		break;

    case APU_EDL:
		S9xSetEchoDelay (byte & 0xf);
		break;

    case APU_C0:
    case APU_C1:
    case APU_C2:
    case APU_C3:
    case APU_C4:
    case APU_C5:
    case APU_C6:
    case APU_C7:
		S9xSetFilterCoefficient (reg >> 4, (signed char) byte);
		break;
    default:
		// XXX
		//printf ("Write %02x to unknown APU register %02x\n", byte, reg);
		break;
    }

	KeyOnPrev|=KeyOn;
	KeyOn=0;

    if (reg < 0x80)
		APU.DSP [reg] = byte;
}

void S9xFixEnvelope (int channel, uint8 gain, uint8 adsr1, uint8 adsr2)
{
	if (adsr1 & 0x80)
	{
		if (S9xSetSoundMode (channel, MODE_ADSR))
			S9xSetSoundADSR (channel, adsr1 & 0xf, (adsr1 >> 4) & 7,
				adsr2 & 0x1f, (adsr2 >> 5) & 7);
	}
	else
	{
		if ((gain & 0x80) == 0)
		{
			if (S9xSetSoundMode (channel, MODE_GAIN))
				S9xSetEnvelopeHeight (channel, (gain & 0x7f) << ENV_SHIFT);
		}
		else
		{
			if (gain & 0x40)
			{
				if (S9xSetSoundMode (channel, (gain & 0x20) ?
					MODE_INCREASE_BENT_LINE : MODE_INCREASE_LINEAR))
					S9xSetEnvelopeRate (channel, env_counter_table[gain & 0x1f], ENV_MAX);
			}
			else
			{
				if (S9xSetSoundMode (channel, (gain & 0x20) ?
					MODE_DECREASE_EXPONENTIAL : MODE_DECREASE_LINEAR))
					S9xSetEnvelopeRate (channel, env_counter_table[gain & 0x1f], 0);
			}
		}
	}
}

void S9xSetAPUControl (uint8 byte)
{
	//if (byte & 0x40)
	//printf ("*** Special SPC700 timing enabled\n");
    if ((byte & 1) != 0 && !APU.TimerEnabled [0])
    {
		APU.Timer [0] = 0;
		IAPU.RAM [0xfd] = 0;
		if ((APU.TimerTarget [0] = IAPU.RAM [0xfa]) == 0)
			APU.TimerTarget [0] = 0x100;
    }
    if ((byte & 2) != 0 && !APU.TimerEnabled [1])
    {
		APU.Timer [1] = 0;
		IAPU.RAM [0xfe] = 0;
		if ((APU.TimerTarget [1] = IAPU.RAM [0xfb]) == 0)
			APU.TimerTarget [1] = 0x100;
    }
    if ((byte & 4) != 0 && !APU.TimerEnabled [2])
    {
		APU.Timer [2] = 0;
		IAPU.RAM [0xff] = 0;
		if ((APU.TimerTarget [2] = IAPU.RAM [0xfc]) == 0)
			APU.TimerTarget [2] = 0x100;
    }
    APU.TimerEnabled [0] = byte & 1;
    APU.TimerEnabled [1] = (byte & 2) >> 1;
    APU.TimerEnabled [2] = (byte & 4) >> 2;

    if (byte & 0x10)
		IAPU.RAM [0xF4] = IAPU.RAM [0xF5] = 0;

    if (byte & 0x20)
		IAPU.RAM [0xF6] = IAPU.RAM [0xF7] = 0;

    if (byte & 0x80)
    {
		if (!APU.ShowROM)
		{
			memmove (&IAPU.RAM [0xffc0], APUROM, sizeof (APUROM));
			APU.ShowROM = TRUE;
		}
    }
    else
    {
		if (APU.ShowROM)
		{
			APU.ShowROM = FALSE;
			memmove (&IAPU.RAM [0xffc0], APU.ExtraRAM, sizeof (APUROM));
		}
    }
    IAPU.RAM [0xf1] = byte;
}

void S9xSetAPUTimer (uint16 Address, uint8 byte)
{
    IAPU.RAM [Address] = byte;

    switch (Address)
    {
    case 0xfa:
		if ((APU.TimerTarget [0] = IAPU.RAM [0xfa]) == 0)
			APU.TimerTarget [0] = 0x100;
		APU.TimerValueWritten [0] = TRUE;
		break;
    case 0xfb:
		if ((APU.TimerTarget [1] = IAPU.RAM [0xfb]) == 0)
			APU.TimerTarget [1] = 0x100;
		APU.TimerValueWritten [1] = TRUE;
		break;
    case 0xfc:
		if ((APU.TimerTarget [2] = IAPU.RAM [0xfc]) == 0)
			APU.TimerTarget [2] = 0x100;
		APU.TimerValueWritten [2] = TRUE;
		break;
    }
}


uint8 S9xGetAPUDSP ()
{
    uint8 reg = IAPU.RAM [0xf2] & 0x7f;

	// Bug fix: Once the value is written to the DSP by the
	// SPC code, we must allow it to read it back immediately
	// despite delaying the write to our 3DS DSP emulated core.
	//
    uint8 byte = IAPU.DSPCopy [reg];
	
    switch (reg)
    {
		case APU_KON:
			break;
		case APU_KOFF:
			break;

		case APU_OUTX + 0x00:
		case APU_OUTX + 0x10:
		case APU_OUTX + 0x20:
		case APU_OUTX + 0x30:
		case APU_OUTX + 0x40:
		case APU_OUTX + 0x50:
		case APU_OUTX + 0x60:
		case APU_OUTX + 0x70:
		if(Settings.FakeMuteFix)
		{
			// hack that is off by default: fixes Terranigma desync
			return (0);
		}
		else
		{
			if (SoundData.channels [reg >> 4].state == SOUND_SILENT)
				return (0);
			return (int8) (SoundData.channels [reg >> 4].out_sample >> 8);
		}

		case APU_ENVX + 0x00:
		case APU_ENVX + 0x10:
		case APU_ENVX + 0x20:
		case APU_ENVX + 0x30:
		case APU_ENVX + 0x40:
		case APU_ENVX + 0x50:
		case APU_ENVX + 0x60:
		case APU_ENVX + 0x70:
			return (S9xGetEnvelopeHeight (reg >> 4));

		case APU_ENDX:
			// To fix speech in Magical Drop 2 6/11/00
			//	APU.DSP [APU_ENDX] = 0;
			
			// Bug fix: The ENDX is written to the APU.DSP
			// so we cannot return IAPU.DSPCopy. This fixes
			// Clock Tower.
			//
			byte = APU.DSP[APU_ENDX];
			break;

		default:
			break;
	}

	return (byte);
}


inline void S9xIncrementAPUTimers()
{
	// SNES_APUTIMER2_CYCLEx10000 = 3355836
	//
	// Bug Fix: Is this an inherent SNES9X bug? The NextAPUTimerPos (int32) has a high 
	// chance of overflowing when the DMA transfer length is large!
	//
	// Unfortunately in devKitPro for 3DS, software 64-bit math is not supported, so we will
	// have to resort to dividing the NextAPUTimerPos by 10 to minimize the possibility
	// of overflow.
	//
	// Hopefully, this change in the SPC timing doesn't cause games to break!
	//
	IAPU.NextAPUTimerPos = IAPU.NextAPUTimerPos + (SNES_APUTIMER2_CYCLEx10000 / 10);	
	IAPU.NextAPUTimerPosDiv10000 = IAPU.NextAPUTimerPos / 1000;
	
	if (APU.TimerEnabled [2])
	{
		APU.Timer [2] ++;
		if (APU.Timer [2] >= APU.TimerTarget [2])
		{
			IAPU.RAM [0xff] = (IAPU.RAM [0xff] + 1) & 0xf;
			APU_SLEEP_NOTE_CHANGE();
			APU.Timer [2] = 0;
		#ifdef SPC700_SHUTDOWN		
			IAPU.WaitCounter++;
			IAPU.APUExecuting = TRUE;
		#endif		
		}
	}

	if (++IAPU.APUTimerCounter == 8)
	{
		IAPU.APUTimerCounter = 0;
		
		if (APU.TimerEnabled [0])
		{
			APU.Timer [0]++;
			if (APU.Timer [0] >= APU.TimerTarget [0])
			{
				IAPU.RAM [0xfd] = (IAPU.RAM [0xfd] + 1) & 0xf;
				APU_SLEEP_NOTE_CHANGE();
				APU.Timer [0] = 0;
			#ifdef SPC700_SHUTDOWN		
				IAPU.WaitCounter++;
				IAPU.APUExecuting = TRUE;
			#endif		    
			}
		}

		if (APU.TimerEnabled [1])
		{
			APU.Timer [1]++;
			if (APU.Timer [1] >= APU.TimerTarget [1])
			{
				IAPU.RAM [0xfe] = (IAPU.RAM [0xfe] + 1) & 0xf;
				APU_SLEEP_NOTE_CHANGE();
				APU.Timer [1] = 0;
			#ifdef SPC700_SHUTDOWN		
				IAPU.WaitCounter++;
				IAPU.APUExecuting = TRUE;
			#endif		    
			}
		}
	}	
}


#ifdef PROBE_CORE
#include "3dslog.h"
#include "memmap.h"
#include <stdlib.h>

SProbeCore g_probeCore;

#ifdef PROBE_CORE_HIST
// the `top` largest entries of a cumulative histogram, eight to a log line,
// as "index=count" (cpu index: table * 256 + opcode byte, in hex)
static void probeCoreLogTop(const char *tag, const u32 *hist, int n, int top)
{
	static u8 used[5 * 256];
	memset(used, 0, sizeof(used));
	char line[200];
	int len = 0;
	for (int k = 0; k < top; k++)
	{
		int best = -1;
		for (int i = 0; i < n; i++)
			if (!used[i] && hist[i] && (best < 0 || hist[i] > hist[best])) best = i;
		if (best < 0) break;
		used[best] = 1;
		len += snprintf(line + len, sizeof(line) - len, " %03x=%u", best, (unsigned)hist[best]);
		if ((k & 7) == 7) { log3dsWrite("[perf][hist] %s%s", tag, line); len = 0; }
	}
	if (len) log3dsWrite("[perf][hist] %s%s", tag, line);
}
#endif

void probeCoreReport(unsigned frames)
{
	// cost of one tick pair, measured once: subtract it by hand from the
	// fields below (calls a frame = acalls + hbcalls + the DMA/HDMA calls)
	static u32 pairNs = 0;
	if (!pairNs)
	{
		u64 acc = 0;
		for (int i = 0; i < 1000; i++) { SProbeCoreScope s(&acc); }
		pairNs = (u32)(acc * 1000000ull / 268111856ull);   // ticks of 1000 pairs to ns of one
		if (!pairNs) pairNs = 1;
	}
	if (!frames) frames = 1;
	const u64 N = frames, TPU = 268111856ull / 1000000ull;
	log3dsWrite("[perf][core] us/frame apu=%u hb=%u hdma=%u dma=%u | per frame acalls=%u hbcalls=%u slowr=%u sloww=%u | tickpair=%u ns",
		(unsigned)(g_probeCore.apuTicks / N / TPU), (unsigned)(g_probeCore.hbTicks / N / TPU),
		(unsigned)(g_probeCore.hdmaTicks / N / TPU), (unsigned)(g_probeCore.dmaTicks / N / TPU),
		(unsigned)(g_probeCore.apuCalls / frames), (unsigned)(g_probeCore.hbCalls / frames),
		(unsigned)(g_probeCore.slowReads / frames), (unsigned)(g_probeCore.slowWrites / frames), (unsigned)pairNs);
#ifdef PROBE_CORE_HIST
	log3dsWrite("[perf][hist] per frame ops=%u aops=%u (timers above are not valid in a HIST build)",
		(unsigned)(g_probeCore.ops / frames), (unsigned)(g_probeCore.aops / frames));
	log3dsWrite("[perf][hist] hottest BEQ at %06x (%u times, taken=%d, flags=%x), code from 4 before: %02x %02x %02x %02x %02x %02x %02x %02x, wait mark %+d, shutdown=%d",
		(unsigned)g_probeCore.beqPC, (unsigned)g_probeCore.beqMax, (int)g_probeCore.beqTaken, (unsigned)g_probeCore.beqFlags, g_probeCore.beqBytes[0], g_probeCore.beqBytes[1], g_probeCore.beqBytes[2], g_probeCore.beqBytes[3],
		g_probeCore.beqBytes[4], g_probeCore.beqBytes[5], g_probeCore.beqBytes[6], g_probeCore.beqBytes[7],
		(int)g_probeCore.beqWaitDelta, (int)g_probeCore.beqShutdown);
	log3dsWrite("[perf][hist] taken branches %u: no mark %u, mark far %u, interrupt due %u (flags %x: nmi %u, irq %u), skipped %u (%u with a masked irq pending)",
		(unsigned)g_probeCore.sdCalls, (unsigned)g_probeCore.sdNoMark, (unsigned)g_probeCore.sdFar,
		(unsigned)g_probeCore.sdFlags, (unsigned)g_probeCore.sdFlagsOr, (unsigned)g_probeCore.sdNmi, (unsigned)g_probeCore.sdIrqOpen, (unsigned)g_probeCore.sdTaken, (unsigned)g_probeCore.sdIrqMasked);
	log3dsWrite("[perf][hist] per frame, opcodes that left for the flags: %u (nmi countdown %u, irq countdown %u, irq masked %u, irq taken %u, other %u)",
		(unsigned)(g_probeCore.flagOps / frames), (unsigned)(g_probeCore.flagNmi / frames), (unsigned)(g_probeCore.flagIrqCount / frames),
		(unsigned)(g_probeCore.flagIrqMasked / frames), (unsigned)(g_probeCore.flagIrqTaken / frames), (unsigned)(g_probeCore.flagOther / frames));
	g_probeCore.flagOps = g_probeCore.flagNmi = g_probeCore.flagIrqCount = g_probeCore.flagIrqMasked = g_probeCore.flagIrqTaken = g_probeCore.flagOther = 0;
	log3dsWrite("[perf][hist] limit checked %u times, out of date %u", (unsigned)g_probeCore.limitChecks, (unsigned)g_probeCore.limitStale);
	g_probeCore.limitChecks = g_probeCore.limitStale = 0;
	// the 65816's side of the same check as the SPC700 hash below: its RAM
	// and registers, equal between two runs that executed the same thing
	{
		u32 h = 2166136261u;
		for (int i = 0; i < 0x20000; i++) h = (h ^ Memory.RAM[i]) * 16777619u;
		h = (h ^ Registers.A.W) * 16777619u; h = (h ^ Registers.X.W) * 16777619u; h = (h ^ Registers.Y.W) * 16777619u;
		h = (h ^ Registers.S.W) * 16777619u; h = (h ^ Registers.D.W) * 16777619u; h = (h ^ Registers.PC) * 16777619u;
		h = (h ^ (u32)CPU.V_Counter) * 16777619u;
		log3dsWrite("[perf][hist] cpu ram hash %08x", (unsigned)h);
	}
	probeCoreLogTop("cpu", &g_probeCore.cpuHist[0][0], 5 * 256, 5 * 256);   // every entry that ran: the tail decides the hot set
	probeCoreLogTop("apu", g_probeCore.apuHist, 256, 40);
	// the SPC700 code that runs at least a tenth as often as its hottest
	// address, with the bytes of each instruction start
	{
		u32 top = 0;
		for (int i = 0; i < 65536; i++) if (g_probeCore.apuPcHist[i] > top) top = g_probeCore.apuPcHist[i];
		int shown = 0;
		for (int i = 0; i < 65536 && shown < 48; i++)
			if (top && g_probeCore.apuPcHist[i] >= top / 10)
			{
				log3dsWrite("[perf][hist] spc %04x x%u: %02x %02x %02x", i, (unsigned)g_probeCore.apuPcHist[i],
					IAPU.RAM[i], IAPU.RAM[(i + 1) & 0xFFFF], IAPU.RAM[(i + 2) & 0xFFFF]);
				shown++;
			}
		log3dsWrite("[perf][hist] spc wait marks %04x %04x counter %d", (unsigned)(IAPU.WaitAddress1 ? IAPU.WaitAddress1 - IAPU.RAM : 0),
			(unsigned)(IAPU.WaitAddress2 ? IAPU.WaitAddress2 - IAPU.RAM : 0), (int)IAPU.WaitCounter);
	}
	// what the SPC700 has written so far: equal between two runs of the same
	// scene means it took the same path (A/B of anything that changes how it
	// is executed; -DPROBE_NO_APU_SLEEP is the base for the sleep)
	{
		u32 h = 2166136261u;
		for (int i = 0; i < 0x10000; i++) h = (h ^ IAPU.RAM[i]) * 16777619u;
		for (int i = 0; i < 4; i++) h = (h ^ APU.OutPorts[i]) * 16777619u;
		log3dsWrite("[perf][hist] spc ram hash %08x, sleeps %u", (unsigned)h, (unsigned)g_apuSleeps);
	}
	g_probeCore.ops = g_probeCore.aops = 0;
#endif
	g_probeCore.apuTicks = g_probeCore.hbTicks = g_probeCore.hdmaTicks = g_probeCore.dmaTicks = 0;
	g_probeCore.apuCalls = g_probeCore.hbCalls = g_probeCore.slowReads = g_probeCore.slowWrites = 0;
}
#endif

int32 g_apuNextEvent = 0;
uint32 g_apuSkips = 0;

SApuSleep g_apuSleep = {};
uint32 g_apuSleeps = 0;

// the frozen counter falls by H_Max every line; pulled forward by whole
// periods before the distance to the CPU's gets anywhere near 31 bits
static const int32 APU_SLEEP_MAX_LAG = 1 << 20;

void S9xAPUSleepReset (void)
{
	g_apuSleep.state = APU_SLEEP_AWAKE;
	g_apuSleep.inhibit = 0;
	g_apuSleep.det.have = 0;
	g_apuSleep.det.dirty = 1;
}

// awake at the last point up to `limit` where straight execution would have
// been in the anchor state; the opcode loop takes it from there
static inline void apuSleepWake (int32 limit)
{
	APU.Cycles = apu_sleep_forward (APU.Cycles, limit, g_apuSleep.period);
	g_apuSleep.state = APU_SLEEP_AWAKE;
	g_apuSleep.det.have = 0;
	g_apuSleep.det.dirty = 1;
}

void S9xAPUSleepSync (void)
{
	if (g_apuSleep.state == APU_SLEEP_ASLEEP)
		APU.Cycles = apu_sleep_forward (APU.Cycles, CPU.Cycles, g_apuSleep.period);
}

// S9xUpdateAPUTimer while asleep: the timers step when the opcode loop would
// have stepped them (position below the CPU's cycle) and nothing executes.
// Returns true when a step is about to change a timer output: then it is
// awake, the step still pending, and the caller runs the opcodes up to it.
static bool apuSleepIdle (void)
{
	// the steps that change no timer output, in one move (apu_sleep.h);
	// the walk below takes what is left: the step that ticks, or all of
	// them when the shortcut declines
	const int32 step = SNES_APUTIMER2_CYCLEx10000 / 10;
	const int32 due = apu_sleep_steps_due (IAPU.NextAPUTimerPos, CPU.Cycles, step);
	if (due > 0)
	{
		const int32 quiet = apu_sleep_quiet_steps (IAPU.APUTimerCounter, APU.TimerEnabled, APU.Timer, APU.TimerTarget);
		const int32 run = due < quiet ? due : quiet;
		if (run > 0)
		{
			IAPU.APUTimerCounter = apu_sleep_advance (run, IAPU.APUTimerCounter, APU.TimerEnabled, APU.Timer);
			IAPU.NextAPUTimerPos += run * step;
			IAPU.NextAPUTimerPosDiv10000 = IAPU.NextAPUTimerPos / 1000;
		}
	}
	while (IAPU.NextAPUTimerPosDiv10000 < CPU.Cycles)
	{
		if (apu_sleep_timer_will_tick (IAPU.APUTimerCounter, APU.TimerEnabled, APU.Timer, APU.TimerTarget))
		{
			apuSleepWake (IAPU.NextAPUTimerPosDiv10000);
			return true;
		}
		S9xIncrementAPUTimers ();
	}
	if (CPU.Cycles - APU.Cycles > APU_SLEEP_MAX_LAG)
		APU.Cycles = apu_sleep_forward (APU.Cycles, CPU.Cycles, g_apuSleep.period);
	return false;
}

// The CPU is about to change a port. The caller has just run
// S9xUpdateAPUTimer; a sleeper has to be brought to the CPU's cycle and stay
// awake, because the loop it proved may read the port next.
void S9xAPUSleepPortWrite (void)
{
	if (g_apuSleep.state != APU_SLEEP_AWAKE)
	{
		apuSleepWake (CPU.Cycles);
		g_apuSleep.inhibit = 1;
		S9xUpdateAPUTimer ();
		g_apuSleep.inhibit = 0;
	}
	APU_SLEEP_NOTE_CHANGE();
}

CORE_HOT void S9xUpdateAPUTimer (void)
{
	CORE_PROF_SCOPE(CORE_PH_APU);
	PROBE_CORE_SCOPE(apuTicks);
	PROBE_CORE_COUNT(apuCalls);
	if (g_apuSleep.state != APU_SLEEP_AWAKE && !apuSleepIdle ())
		return;
	//int opcodesExecuted = 0;
	int32 nextEventCycles = IAPU.NextAPUTimerPosDiv10000;
	if (nextEventCycles >= CPU.Cycles)
		nextEventCycles = CPU.Cycles;
	g_apuNextEvent = nextEventCycles;
	//printf ("S9xAPUTimer:\n");
	while (true)
	{
#ifndef DEBUG_APU
		#define DEBUG_OUTPUT
#else
		#define DEBUG_OUTPUT do { } while (0)

#endif

#ifdef PROBE_CORE_HIST
		#define PROBE_APU_HIST g_probeCore.aops++; g_probeCore.apuHist[*IAPU.PC]++; g_probeCore.apuPcHist[(IAPU.PC - IAPU.RAM) & 0xFFFF]++;
#else
		#define PROBE_APU_HIST
#endif
		#define EXECUTE_ONE_APU_OPCODE \
			if (APU.Cycles > nextEventCycles) break; \
			PROBE_APU_HIST \
			APU.Cycles += APU.S9xAPUCycles [*IAPU.PC]; \
			(*S9xApuOpcodes[*IAPU.PC]) (); \
			DEBUG_OUTPUT
			
		// Execute on the APU.
		//
		//opcodesExecuted = 0;
		while (true) 
		{ 
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
			EXECUTE_ONE_APU_OPCODE
		} 
		//printf ("  opcodes executed %d:\n", opcodesExecuted);

		if (g_apuSleep.state != APU_SLEEP_AWAKE)
		{
			// a branch in this run proved the fixed point and bumped the
			// counter to get here: back to the real one, and the rest of
			// this call is the sleeper's
			APU.Cycles = g_apuSleep.cycles;
			g_apuSleep.state = APU_SLEEP_ASLEEP;
			if (!apuSleepIdle ())
				return;
			nextEventCycles = IAPU.NextAPUTimerPosDiv10000;
			if (nextEventCycles >= CPU.Cycles)
				nextEventCycles = CPU.Cycles;
			g_apuNextEvent = nextEventCycles;
			continue;
		}

		if (nextEventCycles >= CPU.Cycles)
			break;
		else if (nextEventCycles >= IAPU.NextAPUTimerPosDiv10000) 
		{ 
			//printf ("  inc timers:\n");
			
			S9xIncrementAPUTimers(); 
			nextEventCycles = IAPU.NextAPUTimerPosDiv10000;
			if (nextEventCycles >= CPU.Cycles)
				nextEventCycles = CPU.Cycles;
			g_apuNextEvent = nextEventCycles;
		}
		else 
		{
			printf ("Strange: APU cycles:%d nec:%d ntimer:%d\n", APU.Cycles, nextEventCycles, IAPU.NextAPUTimerPosDiv10000);
			break;
		}
	}

	//CPU.PrevCycles = CPU.Cycles;
}

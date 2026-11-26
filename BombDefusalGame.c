/*
 * EL334 - Bomb Defusal Game (simulated wire-selection game)
 * Board: FRDM-K64F + Multi-Function Shield
 * Presentation version: English explanations only; game logic unchanged.
 * Gameplay: hold S1+S2, release, select a wire, win or lose.
 */
#include "MK64F12.h"
#include <stdint.h>

/* ==================== 1. PIN DEFINITIONS ==================== */
/* BIT(n): bit mask for pin number n */
#define BIT(n) (1UL << (n))
#define LATCH 23U
#define CLOCK 3U
#define DATA  12U
#define BUZZ  1U

/* Game states: wait, release buttons, play, win, lose */
enum { WAIT, STARTING, PLAYING, WON, LOST };
/* Sound types: none, wrong, win, timeout */
enum { NO_SOUND, WRONG_SOUND, WIN_SOUND, LOSE_SOUND };

/* S1-S3 button pins on PORTB */
static const uint8_t swPins[3] = {3, 10, 11};
/* D1-D3 LED pins on PORTD; active LOW */
static const uint8_t ledPins[3] = {1, 3, 2};
/* 7-segment codes for digits 0 to 9 */
static const uint8_t seg[10] = {
    0xC0, 0xF9, 0xA4, 0xB0, 0x99,
    0x92, 0x82, 0xF8, 0x80, 0x90
};
static const uint8_t digit[4] = {0xF1, 0xF2, 0xF4, 0xF8};
static const uint16_t place[4] = {1000, 100, 10, 1};

/* ==================== 2. SONG NOTES ==================== */
/* hz: tone frequency; ms: note duration in milliseconds */
typedef struct { uint16_t hz, ms; } NoteData;
/* Jingle Bells V7: notes in playback order */
static const NoteData song[] = {
    {1319,300},{1319,300},{1319,600},
    {1319,300},{1319,300},{1319,600},
    {1319,300},{1568,300},{1047,450},
    {1175,150},{1319,900},
    {1397,300},{1397,300},{1397,450},
    {1397,150},{1397,300},
    {1319,300},{1319,300},{1319,150},
    {1319,300},{1175,300},{1175,300},
    {1319,300},{1175,600},{1568,500}
};
#define SONG_LEN (sizeof(song) / sizeof(song[0]))

/* ==================== 3. GAME VARIABLES ==================== */
/* volatile: value can change inside an interrupt handler */
/* countdown: time left; elapsed: time passed; musicMs: 1-ms clock */
static volatile uint32_t countdown = 60U, elapsed = 0U, musicMs = 0U;
static volatile uint8_t state = WAIT, soundRequest = NO_SOUND;
static volatile uint8_t toneOn = 0U, toneLevel = 0U;
static uint32_t randomCounter = 0U, noteStart = 0U, beepStart = 0U;
/* correctWire: answer; wrongWire: hint; used: already selected */
static uint8_t correctWire = 1U, wrongWire = 2U, used[3] = {0};
static uint8_t hintShown = 0U, songPlaying = 0U, songIndex = 0U;
static uint8_t beepType = NO_SOUND, beepStep = 0U;

/* ==================== 4. CLOCK AND BUZZER ==================== */
/* SysTick interrupt: advance millisecond counter */
void SysTick_Handler(void) { musicMs++; }
/* Read elapsed milliseconds for sound timing */
static uint32_t NowMs(void) { return musicMs; }
/* Active-LOW buzzer: input mode (Hi-Z) turns it off */
static void BuzzerOff(void) { PTA->PDDR &= ~BIT(BUZZ); }
/* Drive PTA1 LOW to turn the buzzer on */
static void BuzzerOn(void) { PTA->PCOR = BIT(BUZZ); PTA->PDDR |= BIT(BUZZ); }

/* ==================== 5. DISPLAY AND LED ==================== */

/* Send 8 bits to shift register, MSB first */
static void Shift(uint8_t value) {
    int i;
    for (i = 7; i >= 0; i--) {
        PTC->PCOR = BIT(CLOCK);
        if (value & (1U << i)) PTC->PSOR = BIT(DATA);
        else PTC->PCOR = BIT(DATA);
        PTC->PSOR = BIT(CLOCK);
    }
    PTC->PCOR = BIT(CLOCK);
}
/* Refresh one display digit per call (4-digit multiplexing) */
static void Display(uint16_t value) {
    static uint8_t pos = 0U;
    uint8_t n = (uint8_t)((value / place[pos]) % 10U);
    PTB->PCOR = BIT(LATCH);
    Shift(seg[n]); Shift(digit[pos]); PTB->PSOR = BIT(LATCH);
    pos = (pos + 1U) & 3U;
}
/* Turn off D1-D3: HIGH turns off active-LOW LEDs */
static void LEDOff(uint8_t wire) {
    if (wire >= 1U && wire <= 3U) PTD->PSOR = BIT(ledPins[wire - 1U]);
}

/* ==================== 6. PIT1 TONE GENERATOR ==================== */
/* Stop PIT1 and silence the buzzer */
static void StopTone(void) {
    PIT->CHANNEL[1].TCTRL = 0U; PIT->CHANNEL[1].TFLG = PIT_TFLG_TIF_MASK;
    toneOn = toneLevel = 0U;
    BuzzerOff();
}
/* PIT1 interrupt occurs once per half-period */
/* Timing formula assumes PIT clock equals SystemCoreClock / 2 */
static void StartTone(uint32_t hz) {
    uint32_t ticks;
    StopTone();
    if (!hz) return;
    ticks = (SystemCoreClock / 2U) / (hz * 2U);
    if (ticks < 2U) ticks = 2U;
    PIT->CHANNEL[1].LDVAL = ticks - 1U; PIT->CHANNEL[1].TFLG = PIT_TFLG_TIF_MASK;
    toneOn = 1U;
    PIT->CHANNEL[1].TCTRL = PIT_TCTRL_TIE_MASK | PIT_TCTRL_TEN_MASK;
}
/* Toggle buzzer output on each PIT1 interrupt */
void PIT1_IRQHandler(void) {
    if (PIT->CHANNEL[1].TFLG & PIT_TFLG_TIF_MASK) {
        PIT->CHANNEL[1].TFLG = PIT_TFLG_TIF_MASK;
        if (toneOn) {
            if (toneLevel) BuzzerOff();
            else BuzzerOn();
            toneLevel ^= 1U;
        }
    }
}

/* ==================== 7. VICTORY SONG ==================== */
/* Start playback from the first note after a correct choice */
static void StartSong(void) {
    songIndex = 0U; songPlaying = 1U;
    noteStart = NowMs(); StartTone(song[0].hz);
}
/* Play sound for 75% of each note, rest 25%; stop after one song */
static void UpdateSong(void) {
    uint32_t t;
    if (!songPlaying) return;
    t = (uint32_t)(NowMs() - noteStart);
    if (t >= (song[songIndex].ms * 75U) / 100U && toneOn) StopTone();
    if (t >= song[songIndex].ms) {
        StopTone(); songIndex++;
        if (songIndex >= SONG_LEN) { songPlaying = 0U; return; }
        noteStart = NowMs(); StartTone(song[songIndex].hz);
    }
}

/* ==================== 8. ALERT SOUNDS ==================== */
/* Start short wrong-choice or timeout alert */
static void StartBeep(uint8_t type) {
    beepType = type; beepStep = 1U;
    beepStart = NowMs(); BuzzerOn();
}
/* Wrong: 120 ms; timeout: 600 ms; then stop */
static void UpdateBeep(void) {
    uint32_t t;
    if (!beepStep || songPlaying) return;
    t = (uint32_t)(NowMs() - beepStart);
    if (beepStep == 1U && t >= (beepType == LOSE_SOUND ? 600U : 120U)) {
        BuzzerOff(); beepStep = 2U; beepStart = NowMs();
    } else if (beepStep == 2U && t >= 100U) {
        beepStep = 0U;
    }
}

/* ==================== 9. COUNTDOWN TIMER ==================== */
/* PIT0 interrupt: update elapsed and remaining time */
/* Verify actual PIT clock: one interrupt must equal one second */
void PIT0_IRQHandler(void) {
    if (PIT->CHANNEL[0].TFLG & PIT_TFLG_TIF_MASK) {
        PIT->CHANNEL[0].TFLG = PIT_TFLG_TIF_MASK;
        if (state == PLAYING) {
            elapsed++;
            if (countdown) countdown--;
            if (!countdown) {
                state = LOST;
                PIT->CHANNEL[0].TCTRL = 0U;
                soundRequest = LOSE_SOUND;
            }
        }
    }
}

/* ==================== 10. GAME RULES AND BUTTONS ==================== */
/* Choose a pseudorandom correct wire, reset game, start at 60 */
static void StartGame(void) {
    uint32_t seed = randomCounter;
    seed ^= seed >> 7; seed ^= seed >> 13;
    seed = seed * 1664525UL + 1013904223UL;
    correctWire = (uint8_t)(seed % 3U) + 1U;
    wrongWire = (correctWire == 1U) ? 2U : 1U;
    countdown = 60U; elapsed = 0U; hintShown = 0U;
    used[0] = used[1] = used[2] = 0U;
    soundRequest = NO_SOUND;
    beepStep = songPlaying = 0U;
    StopTone();
    PTD->PCOR = BIT(1) | BIT(2) | BIT(3); PTD->PSOR = BIT(0);
    PIT->CHANNEL[0].TCTRL = 0U; PIT->CHANNEL[0].TFLG = PIT_TFLG_TIF_MASK;
    state = PLAYING;
    PIT->CHANNEL[0].TCTRL = PIT_TCTRL_TIE_MASK | PIT_TCTRL_TEN_MASK;
}
/* Correct wire wins; wrong wire subtracts 30 seconds */
static void SelectWire(uint8_t wire) {
    if (state != PLAYING || wire < 1U || wire > 3U ||
        used[wire - 1U] || !countdown) return;
    used[wire - 1U] = 1U; LEDOff(wire);
    if (wire == correctWire) {
        state = WON;
        PIT->CHANNEL[0].TCTRL = 0U;
        soundRequest = WIN_SOUND;
    } else {
        NVIC_DisableIRQ(PIT0_IRQn);
        countdown = (countdown > 30U) ? countdown - 30U : 0U;
        if (!countdown) {
            state = LOST;
            PIT->CHANNEL[0].TCTRL = 0U;
            soundRequest = LOSE_SOUND;
        } else soundRequest = WRONG_SOUND;
        NVIC_EnableIRQ(PIT0_IRQn);
    }
}
/* Buttons are active LOW: 1=released, 0=pressed */
/* old=1 and s=0 means a new press (falling edge) */
/* Hold and release S1+S2 to start; show hint after 25 seconds */
static void CheckSwitch(void) {
    static uint8_t old[3] = {1U, 1U, 1U};
    uint8_t s[3], i;
    for (i = 0U; i < 3U; i++)
        s[i] = (PTB->PDIR & BIT(swPins[i])) ? 1U : 0U;
    if (state == WAIT) {
        if (!s[0] && !s[1]) state = STARTING;
    } else if (state == STARTING) {
        if (s[0] && s[1]) StartGame();
    } else if (state == PLAYING) {
        for (i = 0U; i < 3U; i++)
            if (old[i] && !s[i]) SelectWire(i + 1U);
        if (elapsed >= 25U && !hintShown) {
            LEDOff(wrongWire); hintShown = 1U;
        }
    }
    for (i = 0U; i < 3U; i++) old[i] = s[i];
}

/* ==================== 11. HARDWARE SETUP ==================== */
/* Configure clock, GPIO, pull-ups, LEDs, buzzer and PIT timers */
static void HardwareInit(void) {
    uint8_t i;
    SystemCoreClockUpdate();
    SysTick_Config(SystemCoreClock / 1000U);
    SIM->SCGC5 |= SIM_SCGC5_PORTA_MASK | SIM_SCGC5_PORTB_MASK |
                  SIM_SCGC5_PORTC_MASK | SIM_SCGC5_PORTD_MASK;
    PORTA->PCR[BUZZ] = PORT_PCR_MUX(1);
    PTA->PCOR = BIT(BUZZ); PTA->PDDR &= ~BIT(BUZZ);
    PORTB->PCR[LATCH] = PORT_PCR_MUX(1);
    PORTC->PCR[CLOCK] = PORT_PCR_MUX(1); PORTC->PCR[DATA] = PORT_PCR_MUX(1);
    PTB->PDDR |= BIT(LATCH); PTC->PDDR |= BIT(CLOCK) | BIT(DATA);
    for (i = 0U; i < 3U; i++) {
        PORTB->PCR[swPins[i]] = PORT_PCR_MUX(1) |
            PORT_PCR_PE_MASK | PORT_PCR_PS_MASK;
        PTB->PDDR &= ~BIT(swPins[i]);
    }
    for (i = 0U; i < 4U; i++) PORTD->PCR[i] = PORT_PCR_MUX(1);
    PTD->PDDR |= BIT(0) | BIT(1) | BIT(2) | BIT(3);
    PTD->PCOR = BIT(1) | BIT(2) | BIT(3); PTD->PSOR = BIT(0);
    SIM->SCGC6 |= SIM_SCGC6_PIT_MASK;
    PIT->MCR = 0U;
    PIT->CHANNEL[0].LDVAL = SystemCoreClock - 1U;
    PIT->CHANNEL[0].TCTRL = 0U; PIT->CHANNEL[0].TFLG = PIT_TFLG_TIF_MASK;
    PIT->CHANNEL[1].TCTRL = 0U; PIT->CHANNEL[1].TFLG = PIT_TFLG_TIF_MASK;
    NVIC_EnableIRQ(PIT0_IRQn); NVIC_EnableIRQ(PIT1_IRQn);
}

/* ==================== 12. MAIN PROGRAM ==================== */
/* Initialize once, then repeatedly scan buttons, display and sound */
int main(void) {
    uint8_t request;
    HardwareInit();
    while (1) {
        if (state == WAIT || state == STARTING) randomCounter++;
        Display((uint16_t)countdown);
        CheckSwitch();
        if (soundRequest != NO_SOUND) {
            NVIC_DisableIRQ(PIT0_IRQn);
            request = soundRequest; soundRequest = NO_SOUND;
            NVIC_EnableIRQ(PIT0_IRQn);
            if (request == WIN_SOUND) {
                beepStep = 0U;
                BuzzerOff(); StartSong();
            } else StartBeep(request);
        }
        if (songPlaying) UpdateSong();
        else UpdateBeep();
    }
}

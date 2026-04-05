/**
 * Gen~ Modeled Tape Delay for Electro-Smith Daisy Patch Submodule
 * WITH FREEZE/BLUR (D1), PLATE REVERB, CLOCK SYNC (Gate In 1), LED, AND GATE OUT 2 TEMPO
 *
 * HARDWARE CONNECTIONS:
 * ---------------------
 * Knobs:
 * 1. Time     -> ADC 9  (Delay Time / Clock Divider if synced)
 * 2. Feedback -> CV 7   (Intensity)
 * 3. Mix      -> CV 8   (Dry/Wet)
 * 4. Filter   -> ADC 10 (Tone)
 * 5. Reverb   -> ADC 11 (Reverb Dry/Wet | Reverb Size when D2 held)
 *
 * Inputs:
 * - Gate In 1 -> CLOCK INPUT (4 PPQN, syncs delay time)
 * - Audio In  -> L/R
 *
 * Controls:
 * - Button D1        -> FREEZE/BLUR TOGGLE
 * - Button D2        -> SHIFT (hold) / REVERSE (double-tap) / EXIT REVERSE (single tap in reverse)
 *   D2 hold + Reverb knob -> adjusts reverb size (decay time)
 *   D2 double-tap         -> enter reverse delay mode
 *   D2 single tap         -> exit reverse mode (only when reverse is active)
 *
 * Outputs:
 * - Gate Out 2 -> TEMPO CLOCK OUTPUT
 * - Audio Out  -> L/R
 *
 * Indicator:
 * - LED (B8) -> Blinks at tempo, solid when Freeze or Reverse active,
 *               fast-blink when D2 shift is held
 */

#include "daisy_patch_sm.h"
#include "daisysp.h"
#include <cmath>
#include <cstring>

using namespace daisy;
using namespace patch_sm;
using namespace daisysp;

DaisyPatchSM patch;

// Configuration
#define MAX_DELAY_TIME_SEC      5.0f
#define MAX_DELAY               static_cast<size_t>(48000 * MAX_DELAY_TIME_SEC)
#define REVERSE_DELAY_TIME_SEC  MAX_DELAY_TIME_SEC/2  // reverse loop length in seconds (max 3.0)
#define REVERSE_BUFFER_SIZE     static_cast<size_t>(48000 * REVERSE_DELAY_TIME_SEC)
#define REVERB_MAKEUP_GAIN          2.5f   // compensates for comb averaging and mono sum attenuation
#define REVERB_MAX_PREDELAY_MS      100.0f // maximum predelay in milliseconds
#define REVERB_PREDELAY_DEFAULT_MS  10.0f  // default predelay at startup

// Buffers
DelayLine<float, MAX_DELAY> DSY_SDRAM_BSS delMems[2];
float DSY_SDRAM_BSS reverseBufferL[REVERSE_BUFFER_SIZE];
float DSY_SDRAM_BSS reverseBufferR[REVERSE_BUFFER_SIZE];

// Globals
GPIO led;
Switch mode_button;   // D2 — shift / double-tap reverse / single-tap exit
Switch freeze_button; // D1 — freeze/blur
uint32_t last_clock_tick = 0;
float current_delay_ms = 500.0f;
bool is_clocked = false;
float led_phase = 0.0f;
bool reverse_feedback_mode = false;
bool freeze_mode = false;

// D2 state machine
enum D2State { D2_IDLE, D2_TAP1_PRESSED, D2_TAP1_RELEASED, D2_SHIFT };
D2State d2_state = D2_IDLE;
uint32_t d2_state_time = 0;
bool shift_held = false; // true while D2 is in SHIFT state

// --------------------------------------------------------------------------
// DSP FUNCTIONS (Ported from gen~)
// --------------------------------------------------------------------------

float tnhLam(float x) {
    float x2 = x * x;
    float a = (((x2 + 378.0f) * x2 + 17325.0f) * x2 + 135135.0f) * x;
    float b = ((28.0f * x2 + 3150.0f) * x2 + 62370.0f) * x2 + 135135.0f;
    return fclamp(a / b, -1.0f, 1.0f);
}

float softStatic(float x) {
    if (x > 1.0f) return (1.0f - 4.0f / (x + 3.0f)) * 4.0f + 1.0f;
    else if (x < -1.0f) return (1.0f + 4.0f / (x - 3.0f)) * -4.0f - 1.0f;
    else return x;
}

struct OnePole6dB {
    float y0 = 0.0f;
    float sample_rate;
    void Init(float sr) { sample_rate = sr; }
    float Process(float x, float cutoff, int type) {
        float f = fclamp(sinf(cutoff * TWOPI_F / sample_rate), 0.00001f, 0.99999f);
        float lp = y0 + f * (x - y0);
        y0 = lp;
        return (type == 1) ? lp - x : lp;
    }
};

struct TapeHead {
    DelayLine<float, MAX_DELAY> *del;
    OnePole6dB lpFilter, hpFilter;
    float currentDelay = 24000.0f;
    float dc_x = 0.0f, dc_y = 0.0f;

    // Reverse Buffer state
    float *rev_buffer;
    size_t write_idx = 0;
    size_t rev_read_idx = 0;
    bool recording_done = false;

    float next_feedback_signal = 0.0f;

    void Init(float sr, float *buffer_ptr) {
        lpFilter.Init(sr);
        hpFilter.Init(sr);
        rev_buffer = buffer_ptr;
        rev_read_idx = REVERSE_BUFFER_SIZE - 1;
    }

    float Process(float in, float feedback_signal, float delay_samps, float tone_freq, bool reverse_fb_active) {
        
        // --- GAIN STABILITY FIX ---
        // Corrective attenuation factor applied only when in freeze mode 
        float corrected_fb_signal = feedback_signal;
        // Check global flag, not the function argument `reverse_fb_active`
        if (freeze_mode) {
            // 0.768f results in an overall loop gain of ~0.9984 (safe) to prevent blowup.
            corrected_fb_signal *= 0.85f;
        }

        float saturated_signal = tnhLam((in + corrected_fb_signal) * 1.3f);
        del->Write(saturated_signal);
        fonepole(currentDelay, delay_samps, 0.0005f);
        float tape_out = del->ReadHermite(currentDelay);

        // 2. Filters (201 Topology)
        float lp_out = lpFilter.Process(tape_out, tone_freq, 0);
        float hp_out = hpFilter.Process(lp_out, 147.0f, 1);

        // 3. DC Block & Soft Limit -> WET OUTPUT
        float clean_delayed_signal = hp_out - dc_x + 0.995f * dc_y;
        dc_x = hp_out; dc_y = clean_delayed_signal;
        clean_delayed_signal = softStatic(clean_delayed_signal);


        // --- REVERSE FEEDBACK MECHANISM ---
        next_feedback_signal = clean_delayed_signal; // Default feedback source 

        if (reverse_fb_active) {
            // A. Always record the current delayed/filtered signal (WET OUTPUT) into the buffer
            rev_buffer[write_idx] = clean_delayed_signal;

            // B. Check for full buffer (first time only)
            if (!recording_done && write_idx == REVERSE_BUFFER_SIZE - 1) {
                recording_done = true;
            }

            if (recording_done) {
                // C. Read backward for next feedback cycle
                next_feedback_signal = rev_buffer[rev_read_idx];
                if (rev_read_idx == 0) rev_read_idx = REVERSE_BUFFER_SIZE - 1;
                else rev_read_idx--;
            } else {
                 // Use silence until the buffer is full to prevent initial glitches
                next_feedback_signal = 0.0f;
            }
        }

        write_idx = (write_idx + 1) % REVERSE_BUFFER_SIZE;
        return clean_delayed_signal;
    }
};

// --------------------------------------------------------------------------
// PLATE REVERB
// Dattorro-inspired topology: predelay -> parallel LP-combs -> allpass chain
// -> stereo decorrelated allpass output. Brighter and denser than spring,
// no HP filter (plates sustain lows). Reverb size scales comb feedback
// from 0.72 (small/tight) to 0.94 (large/washy).
// Comb delays at ~30-42ms (longer than spring for smoother density).
// LP per comb at ~8kHz (plates sustain highs more than springs).
// --------------------------------------------------------------------------
struct PlateReverb {
    // Predelay: up to REVERB_MAX_PREDELAY_MS, variable read pointer
    static const int PRE = static_cast<int>(48000 * REVERB_MAX_PREDELAY_MS / 1000.0f) + 1;
    // Parallel LP-combs — prime-ish lengths, 30-42ms at 48kHz
    static const int C1 = 1481, C2 = 1637, C3 = 1823, C4 = 2011;
    // Shared allpass diffusers
    static const int A1 = 349, A2 = 499, A3 = 617;
    // Stereo decorrelation allpass (different for L/R)
    static const int A4 = 383, A5 = 521;

    float pre[PRE];
    float c1[C1], c2[C2], c3[C3], c4[C4];
    float a1[A1], a2[A2], a3[A3];
    float a4[A4], a5[A5];
    int   pi, c1i, c2i, c3i, c4i, a1i, a2i, a3i, a4i, a5i;
    float lp1, lp2, lp3, lp4;

    float size;            // 0-1, reverb decay — shift + ADC_11
    int   predelay_samps;  // 0 to PRE-1 — shift + ADC_10

    void Init() {
        memset(this, 0, sizeof(*this));
        size = 0.5f;
        predelay_samps = static_cast<int>(48000 * REVERB_PREDELAY_DEFAULT_MS / 1000.0f);
    }
    void SetSize(float s)      { size = fclamp(s, 0.0f, 1.0f); }
    void SetPredelay(float ms) { predelay_samps = static_cast<int>(fclamp(ms, 0.0f, REVERB_MAX_PREDELAY_MS) * 48000.0f / 1000.0f); }

    // Feedback mapped so knob=0 is a tight room and knob=1 is washy/infinite
    float Feedback() { return 0.72f + size * 0.22f; }

    float Comb(float x, float* buf, int& idx, int len, float g, float& lp) {
        float out = buf[idx];
        // LP at ~8kHz: alpha=0.7 → fc ≈ 0.7*sr/(2π) ≈ 5.3kHz (plate sustains mids/highs)
        lp = out * 0.7f + lp * 0.3f;
        buf[idx] = x + lp * g;
        idx = (idx + 1 >= len) ? 0 : idx + 1;
        return out;
    }

    float Allpass(float x, float* buf, int& idx, int len, float g = 0.5f) {
        float d = buf[idx];
        float w = x + g * d;
        buf[idx] = w;
        idx = (idx + 1 >= len) ? 0 : idx + 1;
        return d - g * w;
    }

    void Process(float inL, float inR, float* outL, float* outR) {
        float in = (inL + inR) * 0.5f;

        // Predelay — read from variable offset behind write head
        int read_idx = pi - predelay_samps;
        if (read_idx < 0) read_idx += PRE;
        float pd = pre[read_idx];
        pre[pi] = in;
        pi = (pi + 1 >= PRE) ? 0 : pi + 1;

        float g = Feedback();

        // Parallel LP-comb bank — slight feedback variation for uneven modal spacing
        float o1 = Comb(pd, c1, c1i, C1, g,            lp1);
        float o2 = Comb(pd, c2, c2i, C2, g * 0.993f,   lp2);
        float o3 = Comb(pd, c3, c3i, C3, g * 0.985f,   lp3);
        float o4 = Comb(pd, c4, c4i, C4, g * 0.976f,   lp4);
        float mix = (o1 + o2 + o3 + o4) * 0.25f;

        // Series allpass diffusion — smooths discrete echoes into dense tail
        mix = Allpass(mix, a1, a1i, A1);
        mix = Allpass(mix, a2, a2i, A2);
        mix = Allpass(mix, a3, a3i, A3);

        // Stereo decorrelation: L and R get different final allpass delays
        // Inject a tiny amount of L-R difference to widen stereo image
        float sideL = mix;
        float sideR = mix + (inR - inL) * 0.08f;
        *outL = Allpass(sideL, a4, a4i, A4, 0.4f);
        *outR = Allpass(sideR, a5, a5i, A5, 0.4f);
    }
};

TapeHead heads[2];
PlateReverb reverb;
float sample_rate;

float MapLog(float input, float min_freq, float max_freq) {
    input = fclamp(input, 0.0f, 1.0f);
    return min_freq * powf(max_freq / min_freq, input);
}

// Clock Divider Mapping: Maps knob position (0-1) to musical divisor
float GetClockDivisor(float knob_position) {
    static const float divisors[] = {
        1.0f / 8.0f,   // 0: 1/32
        1.0f / 6.0f,   // 1: 1/16 triplet
        1.0f / 4.0f,   // 2: 1/16
        3.0f / 8.0f,   // 3: 1/16 dotted
        1.0f / 3.0f,   // 4: 1/8 triplet
        1.0f / 2.0f,   // 5: 1/8
        3.0f / 4.0f,   // 6: 1/8 dotted
        2.0f / 3.0f,   // 7: 1/4 triplet
        1.0f,          // 8: 1/4
        3.0f / 2.0f,   // 9: 1/4 dotted
        4.0f / 3.0f,   // 10: 1/2 triplet
        2.0f,          // 11: 1/2
        3.0f,          // 12: 1/2 dotted
        4.0f,          // 13: 1 bar
        6.0f,          // 14: 1 bar dotted
        8.0f,          // 15: 2 bars
        12.0f,         // 16: 3 bars
        16.0f          // 17: 4 bars
    };
    static const int num_divisors = sizeof(divisors) / sizeof(divisors[0]);

    knob_position = fclamp(knob_position, 0.0f, 1.0f);
    float index = knob_position * (num_divisors - 1);
    int idx = (int)index;
    float frac = index - idx;
    if (idx >= num_divisors - 1) return divisors[num_divisors - 1];
    return divisors[idx] * powf(divisors[idx + 1] / divisors[idx], frac);
}

// --------------------------------------------------------------------------
// CONTROL PROCESSING
// --------------------------------------------------------------------------
void ProcessControls() {
    patch.ProcessAnalogControls();

    uint32_t now = System::GetNow();

    // --- D1: Freeze/Blur ---
    freeze_button.Debounce();
    if (freeze_button.RisingEdge()) {
        freeze_mode = !freeze_mode;
        if (freeze_mode) reverse_feedback_mode = false;
    }

    // --- D2: Shift (hold) / Double-tap enters reverse / Single tap exits reverse ---
    mode_button.Debounce();

    switch (d2_state) {
    case D2_IDLE:
        shift_held = false;
        if (mode_button.RisingEdge()) {
            d2_state = D2_TAP1_PRESSED;
            d2_state_time = now;
        }
        break;

    case D2_TAP1_PRESSED:
        if (now - d2_state_time > 300) {
            // Long press — shift mode engaged
            d2_state = D2_SHIFT;
        } else if (mode_button.FallingEdge()) {
            if (reverse_feedback_mode) {
                // Single tap always exits reverse immediately
                reverse_feedback_mode = false;
                d2_state = D2_IDLE;
            } else {
                // Quick tap — wait to see if a second tap follows
                d2_state = D2_TAP1_RELEASED;
                d2_state_time = now;
            }
        }
        break;

    case D2_TAP1_RELEASED:
        shift_held = false;
        if (mode_button.RisingEdge()) {
            // Second tap within window — double tap: enter reverse
            reverse_feedback_mode = true;
            freeze_mode = false;
            heads[0].recording_done = false;
            heads[1].recording_done = false;
            d2_state = D2_IDLE;
        } else if (now - d2_state_time > 350) {
            // Window expired — single tap, no action (not in reverse mode)
            d2_state = D2_IDLE;
        }
        break;

    case D2_SHIFT:
        shift_held = true;
        if (mode_button.FallingEdge()) {
            shift_held = false;
            d2_state = D2_IDLE;
        }
        break;
    }
}


void AudioCallback(AudioHandle::InputBuffer in, AudioHandle::OutputBuffer out, size_t size) {
    ProcessControls();

    // ----------------------
    // 1. CLOCK / SYNC LOGIC (4 PPQN)
    // ----------------------
    uint32_t now = System::GetNow();
    static uint8_t ppqn_count = 0;
    if (patch.gate_in_1.Trig()) {
        float interval = (float)(now - last_clock_tick);
        if (interval > 10.0f && interval < 1500.0f) {
            current_delay_ms = interval * 4.0f;
            is_clocked = true;
        }
        last_clock_tick = now;
        ppqn_count++;
        if (ppqn_count >= 4) {
            ppqn_count = 0;
            led_phase = 0.0f;
        }
    }
    if (now - last_clock_tick > 2000) is_clocked = false;

    // ----------------------
    // 2. PARAMETER CALCULATIONS
    // ----------------------
    float target_delay_samps;
    float display_delay_ms;
    float raw_time = fclamp(patch.GetAdcValue(ADC_9) + patch.GetAdcValue(CV_1), 0.0f, 1.0f);

    if (is_clocked) {
        float divisor = GetClockDivisor(raw_time);
        display_delay_ms = current_delay_ms * divisor;
        target_delay_samps = (display_delay_ms / 1000.0f) * sample_rate;
    } else {
        float knob_delay_ms = 10.0f + (powf(raw_time, 2.5f) * MAX_DELAY_TIME_SEC * 500.0f);
        target_delay_samps = (knob_delay_ms / 1000.0f) * sample_rate;
        display_delay_ms = knob_delay_ms;
        current_delay_ms = knob_delay_ms;
    }

    float fb_val   = fclamp((patch.GetAdcValue(CV_7) + patch.GetAdcValue(CV_2)) * 1.1f, 0.0f, 1.2f);
    static float tone_freq = 5000.0f; // persists when shift steals ADC_10 for predelay
    float raw_mix  = fclamp(patch.GetAdcValue(CV_8) + patch.GetAdcValue(CV_3), 0.0f, 1.0f);
    float dry_wet  = fclamp((raw_mix - 0.02f) * (1.0f / 0.98f), 0.0f, 1.0f);

    // ADC 11: reverb dry/wet normally; reverb size when shift held
    // ADC 10: tone (Filter) normally; reverb predelay when shift held
    float adc11 = fclamp(patch.GetAdcValue(ADC_11) + patch.GetAdcValue(CV_5), 0.0f, 1.0f);
    static float stored_reverb_mix = 0.0f;
    float reverb_mix = 0.0f;
    if (shift_held) {
        reverb.SetSize(adc11);
        float adc10 = fclamp(patch.GetAdcValue(ADC_10) + patch.GetAdcValue(CV_4), 0.0f, 1.0f);
        reverb.SetPredelay(adc10 * REVERB_MAX_PREDELAY_MS);
        reverb_mix = stored_reverb_mix;
    } else {
        stored_reverb_mix = adc11;
        reverb_mix = stored_reverb_mix;
        tone_freq = MapLog(patch.GetAdcValue(ADC_10) + patch.GetAdcValue(CV_4), 400.0f, 18000.0f);
    }

    if (freeze_mode) {
        fb_val = 1.0f;
        dry_wet = 1.0f;
    }

    // ----------------------
    // 3. AUDIO LOOP
    // ----------------------
    static float feedL = 0.0f;
    static float feedR = 0.0f;

    for (size_t i = 0; i < size; i++) {
        float dL = fclamp(target_delay_samps,        10.0f, (float)MAX_DELAY - 100.0f);
        float dR = fclamp(target_delay_samps + 50.0f, 10.0f, (float)MAX_DELAY - 100.0f);

        float inputL = freeze_mode ? 0.0f : in[0][i];
        float inputR = freeze_mode ? 0.0f : in[1][i];

        float outL = heads[0].Process(inputL, feedL * fb_val, dL, tone_freq, reverse_feedback_mode);
        float outR = heads[1].Process(inputR, feedR * fb_val, dR, tone_freq, reverse_feedback_mode);

        feedL = heads[0].next_feedback_signal;
        feedR = heads[1].next_feedback_signal;

        float preL = (in[0][i] * (1.0f - dry_wet)) + (outL * dry_wet);
        float preR = (in[1][i] * (1.0f - dry_wet)) + (outR * dry_wet);

        float revL, revR;
        reverb.Process(preL, preR, &revL, &revR);

        out[0][i] = preL * (1.0f - reverb_mix) + revL * (reverb_mix * REVERB_MAKEUP_GAIN);
        out[1][i] = preR * (1.0f - reverb_mix) + revR * (reverb_mix * REVERB_MAKEUP_GAIN);

        // LED & gate phase
        float phase_inc = 1.0f / ((display_delay_ms / 1000.0f) * sample_rate);
        led_phase += phase_inc;
        if (led_phase >= 1.0f) led_phase -= 1.0f;
    }

    // Gate out mirrors LED: high for first 10% of the delay cycle
    dsy_gpio_write(&patch.gate_out_2, led_phase < 0.1f ? 1 : 0);
}

int main(void) {
    patch.Init();
    sample_rate = patch.AudioSampleRate();

    led.Init(DaisyPatchSM::B8, GPIO::Mode::OUTPUT);
    freeze_button.Init(DaisyPatchSM::D1, patch.AudioCallbackRate());
    mode_button.Init(DaisyPatchSM::D2, patch.AudioCallbackRate());

    for (int i = 0; i < 2; i++) {
        delMems[i].Init();
        heads[i].del = &delMems[i];
    }
    heads[0].Init(sample_rate, reverseBufferL);
    heads[1].Init(sample_rate, reverseBufferR);

    reverb.Init();

    patch.StartAudio(AudioCallback);

    while (1) {
        bool led_on;
        if (shift_held) {
            // Fast blink at ~10Hz to signal shift mode
            led_on = (System::GetNow() % 100) < 50;
        } else {
            // Tempo blink, solid when freeze or reverse active
            led_on = led_phase < 0.1f || reverse_feedback_mode || freeze_mode;
        }
        led.Write(led_on);
        System::Delay(1);
    }
}

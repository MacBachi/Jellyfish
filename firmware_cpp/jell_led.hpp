#pragma once
#ifndef LED_STRING_HPP
#define LED_STRING_HPP

#include <algorithm>
#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/clocks.h"
#include "ws2812.pio.h" // Ensure this is accessible
#include <cmath>


// Byte order a strip expects on the wire. WS2812B is usually GRB, but strips differ; the
// LED channel test mode (red, green, blue, one second each) shows which one is fitted.
enum class ColourOrder
{
    RGB,
    RBG,
    GRB,
    GBR,
    BRG,
    BGR
};

// Any finite hue to 0..360. fmodf is a library call and keeps the sign; this is two
// instructions on the M33's FPU (floorf is a single vrintm) and runs per pixel.
static inline float wrap_hue(float h)
{
    h -= 360.0f * floorf(h * (1.0f / 360.0f));
    return h < 360.0f ? h : 0.0f;
}

// Interpolate between two hues the short way round the colour circle.
static inline float hue_lerp_shortest(float a, float b, float t)
{
    const float d = wrap_hue(b - a + 180.0f) - 180.0f; // -180..180
    return wrap_hue(a + d * t);
}

class LedString
{
public:
    LedString(PIO pio_in, uint sm_in, uint pin_in, int32_t numLEDs, ColourOrder order = ColourOrder::GRB)
        : pio(pio_in), sm(sm_in), pin(pin_in), numLEDs(numLEDs), colour_order(order)
    {
        h_buf = new float[numLEDs];
        s_buf = new float[numLEDs];
        v_buf = new float[numLEDs];

        // Initialize buffers to zero (black)
        for (int i = 0; i < numLEDs; i++)
        {
            h_buf[i] = 0.0f;
            s_buf[i] = 0.0f;
            v_buf[i] = 0.0f;
        }

        snap_h = new float[numLEDs];
        snap_s = new float[numLEDs];
        snap_v = new float[numLEDs];
        for (int i = 0; i < numLEDs; i++)
            snap_h[i] = snap_s[i] = snap_v[i] = 0.0f;

        rgb_out = new uint8_t[(size_t)numLEDs * 3]();
        words = new uint32_t[numLEDs]();

        posX = new float[numLEDs];
        posY = new float[numLEDs];
        posZ = new float[numLEDs];

        for (int i = 0; i < numLEDs; i++)
        {
            posX[i] = (float)i; // Default x is the index
            posY[i] = 0.0f; // Default y is 0
            posZ[i] = 0.0f; // Default z is 0
        }

        //Set the initial boundary based on the length of the strip
        //If n=100, the furthest LED is at x=99, so max_dist is 99.
        minX = 0;
        maxX = (float)(numLEDs - 1);
        minY = maxY = minZ = maxZ = 0;

        ws2812_init();
    }

    ~LedString()
    {
        delete[] h_buf;
        delete[] s_buf;
        delete[] v_buf;
        delete[] snap_h;
        delete[] snap_s;
        delete[] snap_v;
        delete[] rgb_out;
        delete[] words;
        delete[] posX;
        delete[] posY;
        delete[] posZ;
    } // clean up memory

    // Owns raw buffers and a PIO state machine: copying would double-free and double-claim.
    LedString(const LedString&) = delete;
    LedString& operator=(const LedString&) = delete;

    // coordinate getters
    float get_x(int i) { return posX[i]; }
    float get_y(int i) { return posY[i]; }
    float get_z(int i) { return posZ[i]; }


    void write_pixel_hsv(int index, float h, float s, float v)
    {
        if (index >= 0 && index < numLEDs)
        {
            h_buf[index] = wrap_hue(h);

            s_buf[index] = std::clamp(s, 0.0f, 1.0f);
            v_buf[index] = std::clamp(v, 0.0f, 1.0f);
        }
    }


    // What the strip would show right now if the snapshot were blended in with `mix`
    // (0 = snapshot only, 1 = live buffer only). Hue goes the short way round, weighted
    // by brightness so a pixel fading in from black doesn't start at the black pixel's hue.
    void blended_pixel(int i, float mix, float& h, float& s, float& v) const
    {
        if (mix >= 1.0f)
        {
            h = h_buf[i];
            s = s_buf[i];
            v = v_buf[i];
            return;
        }
        const float va = snap_v[i], vb = v_buf[i];
        const float denom = (1.0f - mix) * va + mix * vb;
        const float w = denom > 1e-4f ? (mix * vb) / denom : mix;
        h = hue_lerp_shortest(snap_h[i], h_buf[i], w);
        s = snap_s[i] + (s_buf[i] - snap_s[i]) * mix;
        v = va + (vb - va) * mix;
    }

    // Freeze what is currently shown (the live buffer, or the blend in progress) so the
    // next frames can crossfade away from it.
    void snapshot(float current_mix = 1.0f)
    {
        for (int i = 0; i < numLEDs; i++)
        {
            float h, s, v;
            blended_pixel(i, current_mix, h, s, v);
            snap_h[i] = h;
            snap_s[i] = s;
            snap_v[i] = v;
        }
    }

    // Turn the buffer into the frame for the strip; push() sends it. brightness (0..1) and
    // hue_offset (degrees) are applied only in the conversion to RGB; the stored HSV values
    // stay untouched. mix < 1 blends from the snapshot towards the live buffer (see
    // blended_pixel). The whole frame is computed before anything goes out: computing a
    // pixel between pushes left gaps on the data line, and a strip with a short reset
    // threshold latches in such a gap (the LEDs before it show the new picture, the rest
    // the old one).
    void prepare_frame(float brightness = 1.0f, float hue_offset = 0.0f, float mix = 1.0f)
    {
        channel_sum = 0;
        for (int i = 0; i < numLEDs; i++)
        {
            uint8_t r_out, g_out, b_out;
            float h, s, v;
            blended_pixel(i, mix, h, s, v);

            // Convert the "Live" HSV state to RGB just for the hardware
            hsv_to_rgb(h + hue_offset, s, v * brightness, r_out, g_out, b_out);

            // Keep a copy of what went out, in RGB regardless of the strip's wire order,
            // for the web page's picture of the jelly.
            channel_sum += (uint32_t)r_out + g_out + b_out;
            rgb_out[i * 3] = r_out;
            rgb_out[i * 3 + 1] = g_out;
            rgb_out[i * 3 + 2] = b_out;

            uint32_t pixel;

            switch (colour_order)
            {
            case ColourOrder::RGB:
                pixel = ((uint32_t)r_out << 16) |
                    ((uint32_t)g_out << 8) |
                    (uint32_t)b_out;
                break;

            case ColourOrder::GRB:
            default:
                pixel = ((uint32_t)g_out << 16) |
                    ((uint32_t)r_out << 8) |
                    (uint32_t)b_out;
                break;

            case ColourOrder::GBR:
                pixel = ((uint32_t)g_out << 16) |
                    ((uint32_t)b_out << 8) |
                    (uint32_t)r_out;
                break;

            case ColourOrder::RBG:
                pixel = ((uint32_t)r_out << 16) |
                    ((uint32_t)b_out << 8) |
                    (uint32_t)g_out;
                break;

            case ColourOrder::BRG:
                pixel = ((uint32_t)b_out << 16) |
                    ((uint32_t)r_out << 8) |
                    (uint32_t)g_out;
                break;

            case ColourOrder::BGR:
                pixel = ((uint32_t)b_out << 16) |
                    ((uint32_t)g_out << 8) |
                    (uint32_t)r_out;
                break;
            }

            words[i] = pixel << 8u;
        }

    }

    // Sum of all colour bytes of the prepared frame, for the current estimate.
    uint32_t colour_sum() const { return channel_sum; }

    // The same for the first n LEDs only: the part of the string actually fitted.
    uint32_t colour_sum(int n) const
    {
        if (n >= numLEDs)
            return channel_sum;
        uint32_t sum = 0;
        for (int i = 0; i < n * 3; i++)
            sum += rgb_out[i];
        return sum;
    }

    // Scale the prepared frame by factor/256 (0..256), every colour byte alike. Rounds down,
    // so the result never exceeds what was asked for.
    void scale_frame(uint32_t factor)
    {
        for (int i = 0; i < numLEDs; i++)
        {
            const uint32_t w = words[i];
            words[i] = ((((w >> 24) & 0xffu) * factor >> 8) << 24)
                     | ((((w >> 16) & 0xffu) * factor >> 8) << 16)
                     | ((((w >> 8) & 0xffu) * factor >> 8) << 8);
        }
        for (int i = 0; i < numLEDs * 3; i++)
            rgb_out[i] = (uint8_t)((rgb_out[i] * factor) >> 8);
        channel_sum = (uint32_t)(((uint64_t)channel_sum * factor) >> 8);
    }

    // Send LED i of the prepared frame; waits while the state machine's FIFO is full.
    // Canvas::show() feeds all strings in turn, one LED each, so every FIFO stays topped up
    // and the whole jelly takes as long as its longest string instead of the sum of all.
    void push(int i) const { pio_sm_put_blocking(pio, sm, words[i]); }

    // The colours of the last prepare_frame(), 3 bytes (R, G, B) per LED.
    const uint8_t* last_rgb() const { return rgb_out; }
    int count() const { return numLEDs; }

    // coordinate mapping method
    void map_pixel(int index, float x, float y, float z)
    {
        if (index >= 0 && index < numLEDs)
        {
            // If this is the first custom map call, reset the default boundary
            if (!has_custom_mapping)
            {
                minX = maxX = x;
                minY = maxY = y;
                minZ = maxZ = z;
                has_custom_mapping = true;
            }

            posX[index] = x;
            posY[index] = y;
            posZ[index] = z;

            // Calculate distance of this specific LED from origin
            float d = sqrtf(x * x + y * y + z * z);

            // Update Extents
            if (x < minX) minX = x;
            if (x > maxX) maxX = x;
            if (y < minY) minY = y;
            if (y > maxY) maxY = y;
            if (z < minZ) minZ = z;
            if (z > maxZ) maxZ = z;
        }
    }

    // Multiply every pixel's brightness by factor (0..1). Effects that draw only a few
    // pixels per frame call this first; whatever they don't redraw fades out over the
    // following frames. That is where drop trails and beat flashes get their tail from.
    void fade(float factor)
    {
        for (int i = 0; i < numLEDs; i++)
        {
            v_buf[i] *= factor;

            // If it's basically dark, kill it to prevent "ghosting"
            if (v_buf[i] < 0.001f) v_buf[i] = 0.0f;
        }
    }

    // Clear the buffer to black. Nothing reaches the LEDs until the next Canvas::show().
    void off()
    {
        for (int i = 0; i < numLEDs; i++)
        {
            h_buf[i] = 0;
            s_buf[i] = 0;
            v_buf[i] = 0;
        }
    }


    float get_min_x() const
    {
        return minX;
    }

    float get_max_x() const
    {
        return maxX;
    }

    float get_min_y() const
    {
        return minY;
    }

    float get_max_y() const
    {
        return maxY;
    }

    float get_min_z() const
    {
        return minZ;
    }

    float get_max_z() const
    {
        return maxZ;
    }


private:
    PIO pio;
    uint sm;
    uint pin;
    int32_t numLEDs;

    ColourOrder colour_order = ColourOrder::GRB;


    float *h_buf, *s_buf, *v_buf;
    float *snap_h, *snap_s, *snap_v; // frozen picture for crossfades
    uint8_t* rgb_out;                // what the last prepare_frame() made, as RGB
    uint32_t* words;                 // the frame as PIO words, pushed in one go
    uint32_t channel_sum = 0;        // sum of the colour bytes in words[]

    // Coordinate buffers
    float* posX;
    float* posY;
    float* posZ;

    void hsv_to_rgb(float h, float s, float v, uint8_t& out_r, uint8_t& out_g, uint8_t& out_b)
    {
        float r_f, g_f, b_f;

        if (s == 0)
        {
            r_f = g_f = b_f = v;
        }
        else
        {
            h = wrap_hue(h) / 60.0f; // hue_offset can take it below 0 or past 360
            int i = (int)h;
            float f = h - i;
            float p = v * (1.0f - s);
            float q = v * (1.0f - s * f);
            float t = v * (1.0f - s * (1.0f - f));

            switch (i)
            {
            case 0: r_f = v;
                g_f = t;
                b_f = p;
                break;
            case 1: r_f = q;
                g_f = v;
                b_f = p;
                break;
            case 2: r_f = p;
                g_f = v;
                b_f = t;
                break;
            case 3: r_f = p;
                g_f = q;
                b_f = v;
                break;
            case 4: r_f = t;
                g_f = p;
                b_f = v;
                break;
            default: r_f = v;
                g_f = p;
                b_f = q;
                break;
            }
        }

        out_r = (uint8_t)(r_f * 255);
        out_g = (uint8_t)(g_f * 255);
        out_b = (uint8_t)(b_f * 255);
    }

    // Canvas Extents
    float minX = 0, maxX = 0;
    float minY = 0, maxY = 0;
    float minZ = 0, maxZ = 0;


    bool has_custom_mapping = false; //defaults to a unit-spaced 1d line without custom mapping

    // Loads the WS2812 program at most once per PIO block and returns its offset.
    // Every LedString on the same PIO shares that single copy of the program.
    static uint ws2812_program_offset(PIO pio)
    {
        static bool loaded[NUM_PIOS] = {};
        static uint offsets[NUM_PIOS] = {};
        const uint index = pio_get_index(pio);
        if (!loaded[index])
        {
            offsets[index] = pio_add_program(pio, &ws2812_program);
            loaded[index] = true;
        }
        return offsets[index];
    }

    //Private: Configures the PIO state machine using the generated header
    void ws2812_init()
    {
        uint offset = ws2812_program_offset(pio);

        // Mark the state machine as taken so SDK drivers that look for a free one
        // (e.g. the CYW43 WLAN driver) don't grab it. Panics on a double assignment.
        pio_sm_claim(pio, sm);

        pio_gpio_init(pio, pin);
        pio_sm_set_consecutive_pindirs(pio, sm, pin, 1, true);

        pio_sm_config c = ws2812_program_get_default_config(offset);
        sm_config_set_sideset_pins(&c, pin);
        sm_config_set_out_shift(&c, false, true, 24);
        sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);

        float div = clock_get_hz(clk_sys) / (800000.0f * 10);
        sm_config_set_clkdiv(&c, div);

        pio_sm_init(pio, sm, offset, &c);
        pio_sm_set_enabled(pio, sm, true);
    }
};

#endif

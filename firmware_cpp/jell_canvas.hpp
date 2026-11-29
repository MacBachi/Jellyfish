#pragma once
#include "jell_led.hpp"
#include "jell_pmw_light.hpp"
#include "jell_config.hpp"


struct Point3
{
    float x;
    float y;
    float z;
};

// One frame buffer for the whole jelly: the ring, the tentacles and the noodles.
// Effects only draw into it; core 1 calls show() once per frame.
class Canvas
{
public:
    Canvas(
        LedString& ring,
        LedString* spokes,
        PwmLight* noodles);

        Point3 ring_position(int pixel) const;
        Point3 spoke_position(int spoke, int pixel) const;

        // Black in the buffers; takes effect with the next show().
        void clear();

        // Push the frame to the hardware. mix < 1 blends from the picture frozen by
        // begin_crossfade() (0) towards the current buffer (1).
        void show(float mix = 1.0f);

        // Freeze what is currently shown so the following frames can blend away from it.
        // current_mix is the blend position of the frame on the LEDs right now (1 if no
        // crossfade is running). The live buffers start over from black.
        void begin_crossfade(float current_mix = 1.0f);

        // Let everything drawn so far fade with time constant tau_s, given dt_s seconds
        // have passed since the last frame. Only effects that want afterglow call this.
        void fade(float dt_s, float tau_s);

        // Global brightness (0..1) and hue offset (degrees), applied when pixels and noodle
        // levels go to the hardware. The stored HSV values are untouched, so fade() and
        // trails are unaffected. Set once per frame from the shared state.
        // Global brightness (0..1) and hue offset (degrees) for the strips. noodles_follow
        // decides whether the noodles are dimmed with them or stay at full output.
        void set_global(float brightness, float hue_offset, bool noodles_follow = true);

        void ring_pixel_hsv(
            int pixel,
            float h,
            float s,
            float v);

        void spoke_pixel_hsv(
            int spoke,
            int pixel,
            float h,
            float s,
            float v);

        void noodle_level(
            int noodle,
            float level);

        Point3 noodle_position(int noodle);

        // The picture on the hardware right now, for the web page: R, G, B per ring LED,
        // then per tentacle LED (tentacle by tentacle), then one brightness byte per noodle.
        // show() publishes it on core 1; copy_frame() may be called from core 0 at any time.
        static constexpr int FRAME_BYTES =
            3 * (JellConfig::NUMBER_LEDS_IN_RING + JellConfig::NUMBER_OF_TENTACLES * JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE)
            + JellConfig::NUMBER_OF_NOODLES;
        void copy_frame(uint8_t* dst) const;

        void all_pixels_hsv(
            float h,
            float s,
            float v);

        void all_noodles_level(
            float level);

        // The current estimate of the last frame before limiting (mA), and the factor the
        // limit scaled it by (1 = untouched). Written by core 1, read for the status page.
        float estimate_ma() const { return estimate_ma_; }
        float current_factor() const { return current_factor_; }

        // How many tentacles hang on this jelly and how many LEDs each has, for the current
        // estimate. Every header is still driven; only the fitted LEDs are counted, and of
        // the tentacles the brightest ones, so it does not matter which headers are used.
        void set_fitted(int tentacles, int leds_each) { fitted_tentacles_ = tentacles; fitted_leds_ = leds_each; }

    private:
        void limit_current();
        volatile int fitted_tentacles_ = JellConfig::DEFAULT_TENTACLES;
        volatile int fitted_leds_ = JellConfig::DEFAULT_TENTACLE_LEDS;
        volatile float estimate_ma_ = 0.0f;
        volatile float current_factor_ = 1.0f;

        LedString& ring;
        LedString* spokes;
        PwmLight* noodles;

        Point3 bounds_max;
        Point3 bounds_min;

        float brightness_ = JellConfig::BRIGHTNESS_MODIFIER;
        float hue_offset_ = 0.0f;
        bool noodles_follow_ = true;

        float noodle_levels_[JellConfig::NUMBER_OF_NOODLES] = {};
        float noodle_snapshot_[JellConfig::NUMBER_OF_NOODLES] = {};

        // Published frame. The sequence counter is odd while core 1 is writing; a reader
        // that sees it change during its copy takes the frame again.
        uint8_t noodle_out_[JellConfig::NUMBER_OF_NOODLES] = {};
        uint8_t frame_[FRAME_BYTES] = {};
        volatile uint32_t frame_seq_ = 0;
        void publish_frame();
};

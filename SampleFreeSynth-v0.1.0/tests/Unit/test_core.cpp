// Basic smoke tests – can be expanded with a real framework later
#include "Core/Types.hpp"
#include "Core/InstrumentProfile.hpp"
#include "DSP/ComplexResonator.hpp"
#include "MeasurementEngine/InharmonicityEstimator.hpp"
#include <iostream>
#include <cmath>
#include <cassert>

int main() {
    using namespace sfs;

    // Profile
    auto p = createDefaultPianoProfile();
    assert(p.numKeys == 88);
    assert(p.keys[0].fundamentalHz > 20.0f);
    assert(!p.keys[40].partials.empty());

    // Resonator stability
    ComplexResonator r;
    r.setup(440.0f, 1.0f, 48000.0f);
    r.excite(1.0f);
    float sum = 0.0f;
    for (int i = 0; i < 48000; ++i) {
        float s = r.process();
        sum += s * s;
        assert(std::isfinite(s));
    }
    assert(sum > 0.0f);

    // Inharmonicity
    std::vector<std::pair<float, float>> peaks = {
        {440.0f, 1.0f}, {881.5f, 0.7f}, {1324.0f, 0.4f}, {1768.0f, 0.25f}
    };
    auto res = InharmonicityEstimator::estimate(peaks, 440.0f);
    assert(res.B > 0.0f && res.B < 0.01f);

    std::cout << "All basic unit tests passed.\n";
    return 0;
}

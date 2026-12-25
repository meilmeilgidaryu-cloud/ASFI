#include "StandaloneApp.hpp"
#include <iostream>

int main(int /*argc*/, char* /*argv*/[]) {
    std::cout << "====================================================\n";
    std::cout << " SampleFreeSynth v0.1.0\n";
    std::cout << " Advanced Sample-Free Instrument Platform\n";
    std::cout << "====================================================\n\n";

    sfs::StandaloneApp app;
    if (!app.initialize(true)) {
        std::cerr << "Initialization failed.\n";
        return 1;
    }

    std::cout << "Profile: " << app.profile().name << "\n";
    std::cout << "Polyphony: " << app.voiceManager().maxVoices() << "\n";
    std::cout << "Starting UI / demo...\n";

    int result = app.run();
    app.shutdown();
    return result;
}

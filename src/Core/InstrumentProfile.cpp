#include "InstrumentProfile.hpp"
#include "Math.hpp"
#include <fstream>
#include <random>
#include <algorithm>

namespace sfs {

static constexpr uint32_t kProfileMagic = 0x53465350; // "SFSP"
static constexpr uint32_t kProfileFormatVersion = 1;

bool saveInstrumentProfile(const InstrumentProfile& profile, const std::string& path) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;

    uint32_t magic = kProfileMagic;
    uint32_t ver = kProfileFormatVersion;
    out.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
    out.write(reinterpret_cast<const char*>(&ver), sizeof(ver));

    auto writeString = [&](const std::string& s) {
        uint32_t len = static_cast<uint32_t>(s.size());
        out.write(reinterpret_cast<const char*>(&len), sizeof(len));
        if (len > 0) out.write(s.data(), len);
    };

    writeString(profile.name);
    writeString(profile.manufacturer);
    writeString(profile.model);
    writeString(profile.measurementEngineVersion);
    writeString(profile.formatVersion);

    out.write(reinterpret_cast<const char*>(&profile.profileId), sizeof(profile.profileId));
    out.write(reinterpret_cast<const char*>(&profile.sampleRateUsed), sizeof(profile.sampleRateUsed));
    out.write(reinterpret_cast<const char*>(&profile.numKeys), sizeof(profile.numKeys));
    out.write(reinterpret_cast<const char*>(&profile.lowestMidiNote), sizeof(profile.lowestMidiNote));
    out.write(reinterpret_cast<const char*>(&profile.overallConfidence), sizeof(profile.overallConfidence));
    out.write(reinterpret_cast<const char*>(&profile.isValidated), sizeof(profile.isValidated));

    out.write(reinterpret_cast<const char*>(&profile.pedal), sizeof(PedalModel));
    out.write(reinterpret_cast<const char*>(&profile.stereoWidth), sizeof(profile.stereoWidth));
    out.write(reinterpret_cast<const char*>(&profile.roomSize), sizeof(profile.roomSize));

    for (int k = 0; k < profile.numKeys; ++k) {
        const auto& key = profile.keys[static_cast<size_t>(k)];
        out.write(reinterpret_cast<const char*>(&key.fundamentalHz), sizeof(float));
        out.write(reinterpret_cast<const char*>(&key.inharmonicityB), sizeof(float));
        out.write(reinterpret_cast<const char*>(&key.numStrings), sizeof(int));
        out.write(reinterpret_cast<const char*>(key.stringDetuneCents.data()), sizeof(float) * 3);

        uint32_t nPartials = static_cast<uint32_t>(std::min(key.partials.size(), size_t(kMaxPartialsPerVoice)));
        out.write(reinterpret_cast<const char*>(&nPartials), sizeof(nPartials));
        for (uint32_t p = 0; p < nPartials; ++p) {
            out.write(reinterpret_cast<const char*>(&key.partials[p]), sizeof(Partial));
        }

        out.write(reinterpret_cast<const char*>(&key.decay), sizeof(MultiStageDecay));
        out.write(reinterpret_cast<const char*>(&key.residual), sizeof(NoiseStatistics));
        out.write(reinterpret_cast<const char*>(&key.hammer), sizeof(HammerModel));
        out.write(reinterpret_cast<const char*>(&key.attackTime), sizeof(float));
        out.write(reinterpret_cast<const char*>(&key.releaseTime), sizeof(float));
        out.write(reinterpret_cast<const char*>(&key.keyOffNoiseGain), sizeof(float));
        out.write(reinterpret_cast<const char*>(&key.confidence), sizeof(float));
    }

    return out.good();
}

bool loadInstrumentProfile(InstrumentProfile& profile, const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;

    uint32_t magic = 0, ver = 0;
    in.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    in.read(reinterpret_cast<char*>(&ver), sizeof(ver));
    if (magic != kProfileMagic || ver != kProfileFormatVersion) return false;

    auto readString = [&](std::string& s) {
        uint32_t len = 0;
        in.read(reinterpret_cast<char*>(&len), sizeof(len));
        s.resize(len);
        if (len > 0) in.read(s.data(), len);
    };

    readString(profile.name);
    readString(profile.manufacturer);
    readString(profile.model);
    readString(profile.measurementEngineVersion);
    readString(profile.formatVersion);

    in.read(reinterpret_cast<char*>(&profile.profileId), sizeof(profile.profileId));
    in.read(reinterpret_cast<char*>(&profile.sampleRateUsed), sizeof(profile.sampleRateUsed));
    in.read(reinterpret_cast<char*>(&profile.numKeys), sizeof(profile.numKeys));
    in.read(reinterpret_cast<char*>(&profile.lowestMidiNote), sizeof(profile.lowestMidiNote));
    in.read(reinterpret_cast<char*>(&profile.overallConfidence), sizeof(profile.overallConfidence));
    in.read(reinterpret_cast<char*>(&profile.isValidated), sizeof(profile.isValidated));

    in.read(reinterpret_cast<char*>(&profile.pedal), sizeof(PedalModel));
    in.read(reinterpret_cast<char*>(&profile.stereoWidth), sizeof(profile.stereoWidth));
    in.read(reinterpret_cast<char*>(&profile.roomSize), sizeof(profile.roomSize));

    for (int k = 0; k < profile.numKeys; ++k) {
        auto& key = profile.keys[static_cast<size_t>(k)];
        in.read(reinterpret_cast<char*>(&key.fundamentalHz), sizeof(float));
        in.read(reinterpret_cast<char*>(&key.inharmonicityB), sizeof(float));
        in.read(reinterpret_cast<char*>(&key.numStrings), sizeof(int));
        in.read(reinterpret_cast<char*>(key.stringDetuneCents.data()), sizeof(float) * 3);

        uint32_t nPartials = 0;
        in.read(reinterpret_cast<char*>(&nPartials), sizeof(nPartials));
        key.partials.resize(nPartials);
        for (uint32_t p = 0; p < nPartials; ++p) {
            in.read(reinterpret_cast<char*>(&key.partials[p]), sizeof(Partial));
        }

        in.read(reinterpret_cast<char*>(&key.decay), sizeof(MultiStageDecay));
        in.read(reinterpret_cast<char*>(&key.residual), sizeof(NoiseStatistics));
        in.read(reinterpret_cast<char*>(&key.hammer), sizeof(HammerModel));
        in.read(reinterpret_cast<char*>(&key.attackTime), sizeof(float));
        in.read(reinterpret_cast<char*>(&key.releaseTime), sizeof(float));
        in.read(reinterpret_cast<char*>(&key.keyOffNoiseGain), sizeof(float));
        in.read(reinterpret_cast<char*>(&key.confidence), sizeof(float));
    }

    return in.good();
}

InstrumentProfile createDefaultPianoProfile() {
    InstrumentProfile p;
    p.name = "Default Acoustic Piano (Procedural)";
    p.manufacturer = "SampleFreeSynth";
    p.model = "Procedural v0.1";
    p.numKeys = kNumKeys;
    p.lowestMidiNote = kMidiNoteMin;
    p.overallConfidence = 0.6f;

    std::mt19937 rng(12345);
    std::uniform_real_distribution<float> detuneDist(-3.0f, 3.0f);

    for (int i = 0; i < kNumKeys; ++i) {
        int midi = kMidiNoteMin + i;
        auto& key = p.keys[static_cast<size_t>(i)];

        key.fundamentalHz = midiNoteToHz(midi);
        float t = static_cast<float>(i) / (kNumKeys - 1);
        key.inharmonicityB = 0.0004f * std::exp(-3.5f * t) + 0.00002f;

        if (midi < 30) key.numStrings = 1;
        else if (midi < 50) key.numStrings = 2;
        else key.numStrings = 3;

        for (int s = 0; s < key.numStrings; ++s) {
            key.stringDetuneCents[s] = (s == 0) ? 0.0f : detuneDist(rng);
        }

        const int nPartials = (midi < 60) ? 32 : 24;
        key.partials.resize(static_cast<size_t>(nPartials));
        for (int n = 1; n <= nPartials; ++n) {
            Partial& pr = key.partials[static_cast<size_t>(n - 1)];
            pr.frequencyRatio = inharmonicPartialFreq(1.0f, key.inharmonicityB, n);
            float brightness = 1.0f - 0.4f * t;
            pr.amplitude = (1.0f / static_cast<float>(n)) * brightness * (0.8f + 0.2f * std::sin(n * 0.7f));
            pr.phase = 0.0f;
            pr.decayRate = 0.8f + 0.15f * static_cast<float>(n) + 2.0f * t;
            pr.confidence = 0.7f;
        }

        key.decay.numStages = 3;
        key.decay.stages[0] = {0.0f,  4.0f + 8.0f * t};
        key.decay.stages[1] = {0.15f, 1.2f + 1.5f * t};
        key.decay.stages[2] = {1.5f,  0.4f + 0.3f * t};

        key.attackTime = 0.003f + 0.004f * (1.0f - t);
        key.releaseTime = 0.08f + 0.1f * (1.0f - t);
        key.keyOffNoiseGain = 0.04f;
        key.confidence = 0.65f;

        key.residual.energy = 0.02f + 0.03f * (1.0f - t);
        key.residual.spectralTilt = -4.0f - 2.0f * t;

        key.hammer.hardness = 0.4f + 0.4f * t;
        key.hammer.contactTime = 0.003f - 0.0015f * t;
    }

    p.soundboardModes = {
        {85.0f,  0.15f, 12.0f, 0.8f},
        {180.0f, 0.10f, 15.0f, 1.2f},
        {320.0f, 0.08f, 18.0f, 1.5f},
        {480.0f, 0.05f, 20.0f, 2.0f}
    };

    p.pedal.sympatheticGain = 0.35f;
    p.stereoWidth = 0.75f;
    p.roomSize = 0.25f;

    return p;
}

} // namespace sfs

#include "hollywood.hpp"

#include "java.hpp"
#include "main.hpp"
#include "mux.hpp"
#include "beatsaber-hook/binary.hpp"
#include "beatsaber-hook/hooking.hpp"

#include "UnityEngine/AudioSettings.hpp"
#include "UnityEngine/Time.hpp"

static constexpr int TIMEOUT_LOOPS = 1000;  // theoretically a bit over a second, given 1ms sleeps

static char* gOutput = nullptr;

static int timeout = 0;
static long currentGameDelta = 0;

// I'm pretty sure this is the same thread as OnAudioFilterRead, but if I sleep there, it locks up
MAKE_HOOK(fmod_output_mix, (nullptr), int, char* output, void* p1, uint p2) {

    if (output != gOutput) {
        logger.debug("setting output to {}", fmt::ptr(output));
        gOutput = output;
    }

    if (!syncTimes)
        return fmod_output_mix(output, p1, p2);

    while (syncTimes) {
        long dspDelta = Hollywood::GetDSPClock() - startDspClock;
        float gameDelta = currentGameTime - startGameTime;
        long gameDeltaInSamples = gameDelta * sampleRate;
        // game time has pulled ahead, allow audio to run
        if (dspDelta < gameDeltaInSamples)
            break;
        // if the game delta hasn't updated for a while, exit
        if (gameDeltaInSamples != currentGameDelta) {
            currentGameDelta = gameDeltaInSamples;
            timeout = 0;
        }
        if (++timeout > TIMEOUT_LOOPS) {
            logger.warn("main thread timed out! allowing audio to continue...");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return fmod_output_mix(output, p1, p2);
}

void Hollywood::InstallHook() {
    logger.info("Installing audio mix hook...");
    bool multiple = false;
    uintptr_t fmod_output_mix_addr = i2c::binary::libunity_unique_pattern(
        multiple,
        "ff 43 02 d1 fa 67 04 a9 ba 04 80 52 fc 6f 03 a9 f8 5f 05 a9 f6 57 06 a9 f4 4f 07 a9 fd 7b 08 a9 fd 03 02 91 a1 1e",
        "FMOD::Output::mix"
    );
    if (fmod_output_mix_addr) {
        logger.info("Found audio mix address: {}", fmod_output_mix_addr);
        INSTALL_HOOK(logger, fmod_output_mix, (void*) fmod_output_mix_addr);
        logger.info("Installed audio mix hook!");
    } else
        logger.warn("Failed to find audio mix address!");
}

long Hollywood::GetDSPClock() {
    if (gOutput) {
        char* system = *(char**) (gOutput + 0x60);
        if (system)
            return *(long*) (system + 0xc88);
    }
    return UnityEngine::AudioSettings::get_dspTime();
}

void Hollywood::SetSyncTimes(bool value) {
    if (value) {
        sampleRate = UnityEngine::AudioSettings::get_outputSampleRate();
        startGameTime = currentGameTime = UnityEngine::Time::get_time();
        startDspClock = GetDSPClock();
    }
    syncTimes = value;
}

void Hollywood::SetScreenOn(bool value) {
    if (getenv("QuestRUE") == nullptr)
        setScreenOn(value);
}

void Hollywood::SetMuteSpeakers(bool value) {
    setMute(value);
}

void Hollywood::MuxFilesSync(std::string_view video, std::string_view audio, std::string_view outputMp4, double fps) {
    Muxer::muxFiles(video, audio, outputMp4, fps);
}

#include "../../soloud.mod/soloud/include/soloud.h"

extern "C" void bmx_test_manual_mixer(SoLoud::Soloud *engine)
{
    // The test pumps the mixer explicitly without opening a playback device.
    if (engine->getBackendId() != SoLoud::Soloud::NULLDRIVER)
        engine->postinit_internal(44100, 512, 0, 2);
}

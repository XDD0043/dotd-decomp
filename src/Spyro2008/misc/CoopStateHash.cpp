// CoopStateHash.cpp - see CoopStateHash.h.
#include "Spyro2008/misc/CoopStateHash.h"

#include <cstring>

#include "Spyro2008/groups/CKGrpS08Hero.h"
#include "Spyro2008/hooks/CKHkS08Hero.h"
#include "Spyro2008/logic/CKS08GameManager.h"
#include "crt/rand.h"
#include "k2000/logic/io/CKLoadingManager.h"
#include "k2000/misc/CKGameLoop.h"
#include "k2000/misc/Engine.h"
#include "k2000/system/CTimeManager.h"
#include "k2000/system/IKTime.h"
#include "platform/net/coop_protocol.h"

namespace dotd::coop {

bool ComputeSyncState(dotd::platform::coop::SyncState* out) {
    if (!out || g_pEngine == nullptr) return false;
    namespace net = dotd::platform::net;

    // 1. RNG state (strongest canary for any gameplay divergence).
    const crt::RandState& rng = crt::ThreadRandState();
    uint64_t hRng = net::Fnv1a64Init();
    hRng = net::Fnv1a64Value(hRng, rng.seed);
    hRng = net::Fnv1a64Value(hRng, rng.initialized);
    hRng = net::Fnv1a64Value(hRng, rng.last);
    hRng = net::Fnv1a64Mix(hRng, rng.table, sizeof(rng.table));
    out->hRng = hRng;

    // 2. World / mode / level / clock state.
    uint64_t hWorld = net::Fnv1a64Init();
    if (g_pEngine->m_gameLoop != nullptr) {
        hWorld = net::Fnv1a64Value(hWorld, g_pEngine->m_gameLoop->m_mode);
    }
    if (g_pEngine->m_loadingManager != nullptr) {
        hWorld = net::Fnv1a64Value(hWorld, g_pEngine->m_loadingManager->m_i32NumCurrentLevel);
        hWorld = net::Fnv1a64Value(hWorld, g_pEngine->m_loadingManager->m_ai8LoadedStream[0]);
    }
    if (g_pEngine->m_timeManager != nullptr && g_pEngine->m_timeManager->m_pTime != nullptr) {
        const float t0 = g_pEngine->m_timeManager->m_pTime->m_afCurrentTime[0];
        hWorld = net::Fnv1a64Value(hWorld, t0);
    }

    // 3. Heroes (Spyro & Cynder) state & world positions.
    uint64_t hHeroes = net::Fnv1a64Init();
    std::memset(out->hero0Pos, 0, sizeof(out->hero0Pos));
    std::memset(out->hero1Pos, 0, sizeof(out->hero1Pos));

    auto* gm = static_cast<CKS08GameManager*>(g_pEngine->m_gameManager);
    if (gm != nullptr) {
        hWorld = net::Fnv1a64Value(hWorld, gm->m_gameState.m_ui8Current);
        hWorld = net::Fnv1a64Value(hWorld, gm->GetPlayerCount());
        auto* grp = static_cast<CKGrpS08Hero*>(gm->m_unk04[1]);
        if (grp != nullptr) {
            hHeroes = net::Fnv1a64Value(hHeroes, grp->m_ui8ControlledHeroCount);
            hHeroes = net::Fnv1a64Value(hHeroes, grp->m_ui8FocusedDragon);
            hHeroes = net::Fnv1a64Value(hHeroes, grp->m_baWorkFlags);
            for (int i = 0; i < 2; ++i) {
                auto* hero = static_cast<CKHkS08Hero*>(grp->m_apHeros[i]);
                if (hero == nullptr) continue;
                const float* pos = &hero->m_unk54c;
                if (i == 0) std::memcpy(out->hero0Pos, pos, sizeof(out->hero0Pos));
                else std::memcpy(out->hero1Pos, pos, sizeof(out->hero1Pos));
                hHeroes = net::Fnv1a64Mix(hHeroes, pos, sizeof(float) * 3);
                hHeroes = net::Fnv1a64Value(hHeroes, hero->m_ui32HeroFlags354);
                hHeroes = net::Fnv1a64Value(hHeroes, hero->m_ui32HeroFlags358);
                hHeroes = net::Fnv1a64Value(hHeroes, hero->m_ui32HeroFlags360);
                hHeroes = net::Fnv1a64Value(hHeroes, hero->m_ui32HeroFlags364);
            }
        }
    }

    out->hHeroes = hHeroes;
    out->hWorld = hWorld;
    return true;
}

}  // namespace dotd::coop

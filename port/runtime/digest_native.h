// port/runtime/digest_native.h: the v1 trace digests computed from the game's own native structs
// field by field, each value serialized big-endian at its declared width in declaration
// order: the same bytes Dolphin's patch hashes out of big-endian MEM1 (port/debug/digest_gc.cpp,
// tools/dolphin/trace_schema.py "Digests"), whatever the x64 layout (vtable at 0, 8-byte
// pointers, padding) of the struct. Templates over the struct types, so the exe instantiates them
// with the game's CCaravanWork / CMonWork / CGameWork / CFlatRuntime2 (port/runtime/game_rows.cpp)
// and port/tests/w12_digest_test.cpp with stand-ins of its own layout, checked against
// digest_gc.cpp on the same values.
//
// What each digest covers (GameCube offsets, digest_gc.cpp's ranges):
//   status    work +0x3E m_statusTimers[39], +0x8C m_statusValues[16]
//   flags     CGameWork m_eventFlags[256], m_eventWork[256]; per caravan m_evtFlags[256] (+0x8A4),
//             m_evtWordArr[256] (+0x9A4)
//   inventory per caravan +0xAC..+0x1FE, +0x200..+0x214
//   caravan   per caravan +0x04..+0x0C, +0x10..+0x24, +0x28..+0xBAC, +0xBC4..+0xC30 (the letters'
//             bitfield words as their MWCC MSB-first value)
//   mon       per monster +0x04..+0x0C, +0x10..+0x24, +0x28..+0x110
//   vm        globals count, globals (cap 4,096), m_bossState, m_bossSubState, m_spawnBits[9],
//             each object in list order (m_id, m_classIndex, m_codePos, m_waitCounter), the count
// Every serializer counts its bytes (Digest::n), so the tests can hold them to the ranges' lengths.
#pragma once

#include <cstddef>
#include <cstdint>

#include "../debug/crc32.h"   // compiled with the game's flags too: compiler builtins, no <type_traits>

namespace ffcc::runtime {

struct Digest {
    ffcc::trace::Crc32 crc;
    size_t n = 0;

    template <class T>
    void put(const T& v) {
        if constexpr (__is_array(T)) {
            for (const auto& e : v) put(e);
        } else if constexpr (__is_enum(T)) {
            put(static_cast<__underlying_type(T)>(v));
        } else {
            static_assert(__is_integral(T), "digests take integer fields only");
            if constexpr (sizeof(T) == 1) crc.be8(uint8_t(v));
            else if constexpr (sizeof(T) == 2) crc.be16(uint16_t(v));
            else if constexpr (sizeof(T) == 4) crc.be32(uint32_t(v));
            else crc.be64(uint64_t(v));
            n += sizeof(T);
        }
    }
    template <class... T>
    void all(const T&... v) {
        (put(v), ...);
    }
};

// CCaravanWork::CLetterWork's first word as MWCC lays it out (MSB first).
template <class L>
inline uint32_t letter_word(const L& l) {
    return uint32_t(l.m_opened & 1) << 31 | uint32_t(l.m_attachmentClaimed & 1) << 30 | uint32_t(l.m_replySent & 1) << 29 |
           uint32_t(l.m_hasReply & 1) << 28 | uint32_t(l.m_attachmentIsGil & 1) << 27 |
           uint32_t(l.m_messageType & 0x1FF) << 18 | uint32_t(l.m_senderId & 0x1FF) << 9 | uint32_t(l.m_attachValue & 0x1FF);
}

// +0x04..+0x0C and +0x10..+0x24 of CGObjWork (skips the vtable, m_ownerObj, m_romWork)
template <class W>
inline void objwork_head(Digest& d, const W& w) {
    d.all(w.m_objType, w.m_saveSlot);
    d.all(w.m_baseDataIndex, w.m_id, w.m_param1, w.m_param2, w.m_maxHp, w.m_hp, w.m_strength, w.m_magic, w.m_defense);
}
// +0x28..+0xAC of CGObjWork
template <class W>
inline void objwork_status_block(Digest& d, const W& w) {
    d.all(w.m_elementResistances, w.m_statusTimers, w.m_statusValues);
}

template <class W>
inline uint32_t status_crc(const W& work) {
    Digest d;
    d.all(work.m_statusTimers, work.m_statusValues);
    return d.crc.value;
}

// per caravan: +0xAC..+0x1FE, +0x200..+0x214
template <class C>
inline void inventory_fields(Digest& d, const C& w) {
    d.all(w.m_equipment, w.m_inventoryItemCount, w.m_inventoryItems);
    d.all(w.m_gil, w.m_commandListInventorySlotRef);
}

// per caravan: the 4 ranges of caravan_crc
template <class C>
inline void caravan_fields(Digest& d, const C& w) {
    objwork_head(d, w);
    objwork_status_block(d, w);
    d.all(w.m_equipment, w.m_inventoryItemCount, w.m_inventoryItems, w.m_treasureFlags, w.m_moneyFlags, w.m_gil,
          w.m_commandListInventorySlotRef, w.m_commandListExtra, w.m_currentCmdListIndex, w.m_weaponIdx,
          w.m_backupEquipment, w.m_backupInventoryItemCount, w.m_backupItems, w.m_backupTreasureFlags,
          w.m_backupMoneyFlags, w.m_backupGil, w.m_backupCommandListInventorySlotRef, w.m_backupCmdlistExtra,
          w.m_backupCurrentCmdListIndex, w.m_backupWeaponIdx, w.m_shopState, w.unk_0x3a8, w.m_jobType,
          w.m_equipEffectFlags, w.m_joybusCaravanId, w.m_letterMeta, w.unk_0x3c8, w.m_name, w.unk_0x3dc,
          w.m_progressValue, w.m_tribeId, w.m_genderFlag, w.m_appearanceVariant, w.unk_0x3e6, w.m_letterCount);
    for (const auto& l : w.m_letters) {
        d.put(letter_word(l));
        d.put(l.m_tempVars);
    }
    d.all(w.m_evtState0, w.m_evtState1, w.m_evtFlags, w.m_evtWordArr, w.m_bonusCondition, w.m_shopBusyFlag,
          w.m_caravanLocalFlags, w.m_cmdListFlags, w.m_baseCmdListSlots, w.m_numCmdListSlots);
    // +0xBAC..+0xBC4: the two float cursors, not digested
    d.all(w.m_artifactRelated, w.m_tempBuffFlags, w.m_tempBuffIndex, w.m_tempStatBuffTimer, w.m_tempStatBuffId,
          w.m_equipEffectParams, w.m_shopRequestState, w.m_shopRequestFlags, w.m_shopParam, w.m_shopListCount,
          w.m_shopList, w.m_shopExtraState, w.m_shopExtraFlags, w.m_shopArgs, w.m_baseStrength, w.m_baseMagic,
          w.m_baseDefense, w.unk_0xc1e, w.unk_0xc1f, w.m_shopRandSeed, w.m_shopData0, w.m_shopData1, w.m_shopData2);
}
inline constexpr size_t kCaravanDigestBytes = (0x0C - 0x04) + (0x24 - 0x10) + (0xBAC - 0x28) + (0xC30 - 0xBC4);
inline constexpr size_t kInventoryDigestBytes = (0x1FE - 0xAC) + (0x214 - 0x200);

template <class M>
inline void mon_fields(Digest& d, const M& w) {
    objwork_head(d, w);
    objwork_status_block(d, w);
    d.all(w.unk_0xac, w.unk_0xb4, w.m_actionItems, w.m_actionAnimations);
}
inline constexpr size_t kMonDigestBytes = (0x0C - 0x04) + (0x24 - 0x10) + (0x110 - 0x28);

// flags_crc: the game work's flags, then each caravan's
template <class GW, class C, size_t N>
inline uint32_t flags_crc(const GW& gw, const C (&caravans)[N]) {
    Digest d;
    d.all(gw.m_eventFlags, gw.m_eventWork);
    for (const C& c : caravans) d.all(c.m_evtFlags, c.m_evtWordArr);
    return d.crc.value;
}
template <class C, size_t N>
inline uint32_t inventory_crc(const C (&caravans)[N]) {
    Digest d;
    for (const C& c : caravans) inventory_fields(d, c);
    return d.crc.value;
}
template <class C, size_t N>
inline uint32_t caravan_crc(const C (&caravans)[N]) {
    Digest d;
    for (const C& c : caravans) caravan_fields(d, c);
    return d.crc.value;
}
template <class M, size_t N>
inline uint32_t mon_crc(const M (&mons)[N]) {
    Digest d;
    for (const M& m : mons) mon_fields(d, m);
    return d.crc.value;
}

// vm_crc over a CFlatRuntime2-shaped VM. m_id is an address (m_stackStorage + offset,
// cflat_runtime.cpp createObject): with stack_gc_base != 0 it is reported as the GameCube address
// it would have (stack_gc_base + its offset into m_stackStorage), else as the port's own value.
// bad: bit 8 = globals unreadable (count > 4,096 or no storage), bit 9 = the list ran past 1,024.
template <class VM>
inline uint32_t vm_crc(const VM& vm, uint32_t stack_gc_base, uint32_t* bad) {
    Digest d;
    const uint32_t count = uint32_t(vm.m_permanentVarCount);
    d.put(count);
    if (count > 4096 || (count != 0 && !vm.m_permanentVarValues)) {
        if (bad) *bad |= 1u << 8;
    } else {
        for (uint32_t i = 0; i < count; ++i) d.put(uint32_t(vm.m_permanentVarValues[i]));
    }
    d.all(vm.m_bossState, vm.m_bossSubState, vm.m_spawnBits);
    const auto* sentinel = &vm.m_objectSentinel;
    const uintptr_t stack = reinterpret_cast<uintptr_t>(vm.m_stackStorage);
    uint32_t n = 0;
    for (const auto* obj = sentinel->m_next; obj && obj != sentinel; obj = obj->m_next) {
        if (n >= 1024) {
            if (bad) *bad |= 1u << 9;
            break;
        }
        uint32_t id = uint32_t(obj->m_id);
        if (stack_gc_base && stack) id = uint32_t(stack_gc_base + (uint32_t(obj->m_id) - uint32_t(stack)));
        d.all(id, obj->m_classIndex, uint32_t(obj->m_codePos), obj->m_waitCounter);
        ++n;
    }
    d.put(n);
    return d.crc.value;
}

}  // namespace ffcc::runtime

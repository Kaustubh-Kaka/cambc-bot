// Me: cached state of the champion this bot controls, plus damage estimates.
// Uses the raw engine records so a refresh costs a handful of host calls.
#include "forge.h"

#include <algorithm>

Me me;

Role role_for(bc::champion_type type) {
    using T = bc::champion_type;
    Role r;
    switch (type) {
    case T::cassi: r.stat = MainStat::focus; r.melee = false; r.linked = true; break;
    case T::issac: r.stat = MainStat::strength; r.melee = true; r.linked = true; break;
    case T::stellar:
    case T::prism: r.stat = MainStat::focus; r.melee = false; break;
    case T::vesper_vale:
    case T::willow:
    case T::tavi: r.stat = MainStat::strength; r.melee = false; break;
    default: r.stat = MainStat::strength; r.melee = true; break; // ryth vendetta marcella ren varg
    }
    if (cfg::kFocusRenTavi && (type == T::ren || type == T::tavi)) r.stat = MainStat::focus;
    return r;
}

void Me::refresh_basic() {
    bc::detail::champion_info ci{};
    bc::detail::check(bc::detail::sdk_champion(handle, &ci));
    const auto st = bc::champion_state::from_bits_retain(static_cast<std::uint32_t>(ci.state));
    alive = !st.is_dead();
    recalling = st.contains(bc::champion_state::recalling);
    submitting = st.contains(bc::champion_state::submitting_gems);
    teleporting = st.contains(bc::champion_state::teleporting);
    can_move = st.contains(bc::champion_state::can_move);
    can_attack = st.contains(bc::champion_state::can_attack);
    can_cast = st.contains(bc::champion_state::can_cast);
    if (!alive) return;
    if constexpr (cfg::kFixActions) {
        const auto restrictions = bc::self().restrictions();
        can_move = can_move && !restrictions.contains(bc::buff_restrictions::move);
        can_attack = can_attack && !restrictions.contains(bc::buff_restrictions::attack);
        can_cast = can_cast && !restrictions.contains(bc::buff_restrictions::cast);
    }
    pos = { ci.x, ci.y };
    hp = ci.health;
    max_hp = std::max(1.0f, ci.max_health);
    str = ci.strength;
    foc = ci.focus;
    range = ci.attack_range;
    on_spawn = world.initialised && world.in_bounds(pos) && world.home_f.at(world.idx(pos)) == 0;
}

void Me::refresh_items() {
    auto& s = bc::self();
    const auto items = s.item_count();
    using IT = bc::item_type;
    has_jungle = items[IT::jungle_emblem_of_strength] + items[IT::jungle_emblem_of_focus] + items[IT::jungle_emblem_of_health] > 0;
    has_monster = items[IT::monster_emblem_of_strength] + items[IT::monster_emblem_of_focus] + items[IT::monster_emblem_of_health] > 0;
    has_durability = items[IT::durability_emblem_of_strength] + items[IT::durability_emblem_of_focus] + items[IT::durability_emblem_of_health] > 0;
    std::array<std::uint32_t, 4> cons{};
    if (bc::detail::sdk_champion_consumables(handle, cons.data()) == 0) has_lock = cons[2] > 0; // raw id 2 = altar lock
    items_checked_round = world.round;
}

void Me::refresh_full() {
    auto& s = bc::self();
    static bool identity_cached = false;
    if (!identity_cached) {
        identity_cached = true;
        // First call: cache identity and the immutable ability metadata.
        handle = static_cast<std::uint32_t>(static_cast<bc::handle_champion_t>(s));
        type = s.champion_name();
        role = role_for(type);
        const auto abs = s.abilities();
        for (int i = 0; i < 2; ++i) {
            Ability a;
            const auto& info = abs[i].info();
            if (info) {
                a.slot = i;
                std::visit([&](const auto& v) {
                    using V = std::decay_t<decltype(v)>;
                    a.kind = V::kind;
                    a.excl_move = v.exclusive_with_movement;
                    if constexpr (requires { v.range; }) a.range = v.range;
                    if constexpr (requires { v.modifier; }) a.modifier = v.modifier;
                    if constexpr (requires { v.enhanced_attack; }) a.enhanced = v.enhanced_attack;
                }, *info);
            }
            abilities[i] = a;
        }
    }
    refresh_basic();
    std::uint32_t v = 0;
    if (bc::detail::sdk_champion_gold(handle, &v) == 0) gold = v;
    moved = cast = attacked = false;
    if (!alive) return;
    if (bc::detail::sdk_champion_gems(handle, &v) == 0) gems = v;

    damaged = hp_last_turn >= 0 && hp < hp_last_turn - 0.5f;
    hp_last_dmg = damaged ? hp_last_turn - hp : 0.0f;
    hp_last_turn = hp;

    for (auto& a : abilities) {
        if (a.slot < 0) continue;
        std::int32_t cd = 1;
        a.ready = bc::detail::sdk_champion_cooldown(handle, static_cast<std::uint32_t>(a.slot), &cd) == 0 && cd == 0;
    }
    if (on_spawn || world.round - items_checked_round >= 25) refresh_items();
}

Ability* Me::find(bc::ability_kind k) {
    for (auto& a : abilities)
        if (a.slot >= 0 && a.kind == k) return &a;
    return nullptr;
}

float Me::camp_mitigation() const {
    return (has_jungle ? 0.7f : 1.0f) * (has_durability ? 0.9f : 1.0f);
}

float Me::camp_dps(const Group& g) const {
    float d = str;
    const int n = static_cast<int>(g.members.size());
    // kCampModel2: splash and radius-1 spells hit every member next to the target (a vertical
    // wolf triple: the middle wolf and both others), every ability on its 8-round cooldown.
    const float hits = cfg::kCampModel2 ? 1.0f + static_cast<float>(std::min(g.adj_max, n - 1)) : 0.0f;
    const bool splash = type == bc::champion_type::varg && n >= 2;
    for (const auto& a : abilities) {
        if (a.slot < 0) continue;
        switch (a.kind) {
        case bc::ability_kind::attack_reset: d += str * 0.125f * (cfg::kCampModel2 && splash ? hits : 1.0f); break;
        case bc::ability_kind::damage:
        case bc::ability_kind::cc: d += a.modifier * foc * 0.125f; break;
        case bc::ability_kind::aoe_damage:
            d += cfg::kCampModel2 ? a.modifier * foc * hits * 0.125f : a.modifier * foc * static_cast<float>(std::min(n, 3)) * 0.1f;
            break;
        default: break;
        }
    }
    if (cfg::kCampModel2 && splash) d += str * (hits - 1.0f);                                      // splash
    else if (type == bc::champion_type::varg && n >= 2) d += str * 0.8f;                          // splash
    if (type == bc::champion_type::ren) d += 0.2f * foc * static_cast<float>(std::min(g.attackers, 3)); // retaliation
    if (has_monster) d *= 1.1f;
    return std::max(1.0f, d);
}

//////////////////////////////////////////////////////////////////////
// HudItem.cpp: класс родитель для всех предметов имеющих
//				собственный HUD (CWeapon, CMissile etc)
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "HudItem.h"
#include "player_hud.h"
#include "../xr_3da/gamemtllib.h"
#include <array>
#include "HUDManager.h"
#include "Weapon.h"
#include "ActorCondition.h"
#include "Missile.h"
#include "../xr_3da/x_ray.h"
#include "../../xr_3da/igame_persistent.h"
#include "Pda.h"
#include "Actor.h"
#include "Actor_Flags.h"
#include "xr_level_controller.h"
#include "level.h"
#include "entity_alive.h"
#include "ai_space.h"
#include "script_engine.h"
#include "script_game_object.h"
#include <unordered_map>

ENGINE_API extern float psHUD_FOV_def;

namespace
{
// Anomaly-compatible Lua bridge for scripted_snd / anim mutators.
// Scripts define _G.CHudItem__PlayHUDMotion(anm_table, obj) and optionally
// _G.CHudItem__OnAnimationEnd(obj, section, motion, state, slot).
bool CallPlayHUDMotionScript(shared_str& motion, bool& mix_in, u32& state, float& speed, CGameObject& go)
{
    ::luabind::functor<::luabind::object> funct;
    if (!ai().script_engine().functor("_G.CHudItem__PlayHUDMotion", funct))
        return false;

    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());
    table["anm_name"] = *motion;
    table["anm_mixin"] = mix_in;
    table["anm_state"] = state;
    table["anm_speed"] = speed;

    const ::luabind::object output = funct(table, go.lua_game_object());
    if (!output || output.type() != LUA_TTABLE)
        return false;

    const ::luabind::object name = output["anm_name"];
    const ::luabind::object mixin = output["anm_mixin"];
    const ::luabind::object st = output["anm_state"];
    const ::luabind::object spd = output["anm_speed"];
    if (name && name.type() == LUA_TSTRING)
        motion = ::luabind::object_cast<LPCSTR>(name);
    if (mixin && mixin.type() == LUA_TBOOLEAN)
        mix_in = ::luabind::object_cast<bool>(mixin);
    if (st && st.type() == LUA_TNUMBER)
        state = ::luabind::object_cast<u32>(st);
    if (spd && spd.type() == LUA_TNUMBER)
        speed = ::luabind::object_cast<float>(spd);

    return true;
}

void CallOnAnimationEndScript(CGameObject& go, LPCSTR section, LPCSTR motion, u32 state, u32 slot)
{
    ::luabind::functor<void> funct;
    if (!ai().script_engine().functor("_G.CHudItem__OnAnimationEnd", funct))
        return;

    funct(go.lua_game_object(), section, motion, state, slot);
}
} // namespace

CHudItem::CHudItem()
{
    m_huditem_flags.zero();
    m_animation_slot = u32(-1);

    EnableHudInertion(TRUE);
    AllowHudInertion(TRUE);
    m_bobbing = std::make_unique<CWeaponBobbing>(this);
    m_current_motion_def = nullptr;
}

DLL_Pure* CHudItem::_construct()
{
    m_object = smart_cast<CPhysicItem*>(this);
    VERIFY(m_object);

    m_item = smart_cast<CInventoryItem*>(this);
    VERIFY(m_item);

    return (m_object);
}

void CHudItem::Load(LPCSTR section)
{
    world_sect = section;

    // загрузить hud, если он нужен
    if (pSettings->line_exist(section, "hud"))
    {
        hud_sect = pSettings->r_string(section, "hud");

        if (pSettings->line_exist(hud_sect, "allow_inertion"))
            EnableHudInertion(pSettings->r_bool(hud_sect, "allow_inertion"));

        if (pSettings->line_exist(hud_sect, "allow_bobbing"))
            allow_bobbing = pSettings->r_bool(hud_sect, "allow_bobbing");

        hud_recalc_koef = READ_IF_EXISTS(pSettings, r_float, hud_sect, "hud_recalc_koef",
                                         1.35f); // На калаше при 1.35 вроде норм смотрится, другим стволам возможно придется подбирать другие значения.
    }

    m_animation_slot = pSettings->r_u32(section, "animation_slot");

    m_nearwall_on = READ_IF_EXISTS(pSettings, r_bool, section, "nearwall_on", IS_OGSR_GA ? true : READ_IF_EXISTS(pSettings, r_bool, "features", "default_nearwall_on", true));
    AimAlt = READ_IF_EXISTS(pSettings, r_bool, section, "use_alt_aim_hud", false);

    // Координаты офсетов для сдвига худа нашел в интернетах :)
    static std::array<std::tuple<float, float, Fvector, Fvector, float, float>, _CollisionWeaponTypesCount_> CollisionParamsBase{{
        // Min, Max dist, offset, rotate, HudFov, HudFov Aim
        {0.25f, 0.95f, {-0.0615f, -0.4380f, 0.1235f}, {-0.9219f, -0.0972f, 0.2525f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // Общие для всех оружий
        {0.25f, 0.70f, {-0.1000f, -0.5537f, 0.0350f}, {-1.0630f, 0.1751f, -0.0600f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.20f : 0.10f}, // Пистолеты
        {0.30f, 1.30f, {-0.0615f, -0.4380f, 0.1235f}, {-0.9219f, -0.0972f, 0.2525f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // СВД и прочие длинные снайперки
        {0.35f, 1.85f, {-0.0399f, 0.0929f, -0.0589f}, {0.3908f, 0.0488f, -0.0193f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // РПГ
        {0.25f, 0.80f, {0.0015f, -0.5655f, 0.1240f}, {-1.0319f, 0.0678f, 0.0700f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // РГ-6
        {0.25f, 0.80f, {-0.0406f, -0.4191f, 0.1718f}, {-0.8981f, -0.1101f, 0.4420f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // Гроза
        {0.25f, 0.80f, {-0.0335f, -0.4618f, 0.1098f}, {-0.9119f, -0.0973f, 0.4143f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // ФН2000
        {0.25f, 0.60f, {-0.0650f, -0.5170f, 0.0465f}, {-1.0405f, 0.1051f, -0.0350f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // БМ-16
        {0.30f, 0.50f, {-0.0025f, -0.4045f, -0.1415f}, {-0.7900f, 0.0100f, 0.f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // Болт
        {0.25f, 0.65f, {0.0120f, -0.4780f, -0.1150f}, {-0.6250f, -0.0725f, -0.1950f}, 0.5f, 1.f}, // Детектор
        {0.30f, 0.50f, {-0.0025f, -0.4045f, -0.1415f}, {-0.7900f, 0.0100f, 0.f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.25f : 0.15f}, // Нож, гранаты и прочее
        {0.25f, 0.70f, {0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}, IS_OGSR_GA ? 0.5f : 0.25f, IS_OGSR_GA ? 0.40f : 0.30f}, // Бинокль
    }};
    const size_t type = GetWeaponTypeForCollision();
    const auto& CollisionParams = CollisionParamsBase.at(type);

    m_nearwall_hud_offset_speed = 0.1f;

    if (m_nearwall_on)
    {
        // Параметры изменения коллизии когда игрок стоит вплотную к стене
        m_nearwall_hud_offset_speed = READ_IF_EXISTS(pSettings, r_float, section, "nearwall_hud_offset_speed", 0.1f); // Скорость поднятия\опускания ствола
        m_nearwall_dist_min =
            READ_IF_EXISTS(pSettings, r_float, section, "nearwall_dist_min", std::get<0>(CollisionParams)); // Максимальное расстояние, на которое камера ГГ может упереться к стене
        m_nearwall_dist_max = READ_IF_EXISTS(pSettings, r_float, section, "nearwall_dist_max", std::get<1>(CollisionParams)); // Расстояние, ближе которого начинаем поднимать ствол
        m_nearwall_target_hud_offset = READ_IF_EXISTS(pSettings, r_fvector3, section, "nearwall_target_hud_offset", std::get<2>(CollisionParams)); // Максимальный оффсет худа
        m_nearwall_target_hud_rotate = READ_IF_EXISTS(pSettings, r_fvector3, section, "nearwall_target_hud_rotate", std::get<3>(CollisionParams)); // Максимальный поворот худа
        m_nearwall_target_hud_fov = READ_IF_EXISTS(pSettings, r_float, section, "nearwall_target_hud_fov", std::get<4>(CollisionParams));
        m_nearwall_target_aim_hud_fov = READ_IF_EXISTS(pSettings, r_float, section, "nearwall_target_aim_hud_fov", std::get<5>(CollisionParams));
        m_nearwall_speed_mod = READ_IF_EXISTS(pSettings, r_float, section, "nearwall_speed_mod", 10.f);
    }

    // if (pSettings->line_exist(hud_sect, "hud_fov"))
    //     m_base_fov = READ_IF_EXISTS(pSettings, r_float, hud_sect, "hud_fov", 0.0f);
    // else
    m_base_fov = READ_IF_EXISTS(pSettings, r_float, section, "hud_fov", 0.0f);

    m_nearwall_last_hud_fov = m_base_fov > 0.0f ? m_base_fov : psHUD_FOV_def;

    ////////////////////////////////////////////
    m_strafe_offset[0][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "strafe_hud_offset_pos", (Fvector{0.025f, 0.f, 0.f}));
    m_strafe_offset[1][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "strafe_hud_offset_rot", (Fvector{0.f, 0.f, 5.5f}));

    m_strafe_offset[0][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "strafe_aim_hud_offset_pos", (Fvector{0.f, 0.f, 0.f}));
    m_strafe_offset[1][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "strafe_aim_hud_offset_rot", (Fvector{0.f, 0.f, 3.5f}));

    m_strafe_offset[2][0].set(READ_IF_EXISTS(pSettings, r_bool, section, "strafe_enabled", true), READ_IF_EXISTS(pSettings, r_float, section, "strafe_transition_time", 0.25f),
                              0.f);
    m_strafe_offset[2][1].set(READ_IF_EXISTS(pSettings, r_bool, section, "strafe_aim_enabled", true),
                              READ_IF_EXISTS(pSettings, r_float, section, "strafe_aim_transition_time", 0.15f), 0.f);

    ////////////////////////////////////////////
    ////////////////////////////////////////////
    m_lookout_offset[0][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "lookout_hud_offset_pos", (Fvector{0.045f, 0.f, 0.f}));
    m_lookout_offset[1][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "lookout_hud_offset_rot", (Fvector{0.f, 0.f, 10.f}));

    m_lookout_offset[0][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "lookout_aim_hud_offset_pos", (Fvector{0.f, 0.f, 0.f}));
    m_lookout_offset[1][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "lookout_aim_hud_offset_rot", (Fvector{0.f, 0.f, 15.f}));

    m_lookout_offset[2][0].set(READ_IF_EXISTS(pSettings, r_bool, section, "lookout_enabled", true), READ_IF_EXISTS(pSettings, r_float, section, "lookout_transition_time", 0.25f),
                               0.f);
    m_lookout_offset[2][1].set(READ_IF_EXISTS(pSettings, r_bool, section, "lookout_aim_enabled", true),
                               READ_IF_EXISTS(pSettings, r_float, section, "lookout_aim_transition_time", 0.15f), 0.f);
    ////////////////////////////////////////////
    ////////////////////////////////////////////
    m_jump_offset[0][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "jump_hud_offset_pos", (Fvector{0.f, 0.05f, 0.03f}));
    m_jump_offset[1][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "jump_hud_offset_rot", (Fvector{0.f, -10.f, -10.f}));

    m_jump_offset[0][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "jump_aim_hud_offset_pos", (Fvector{0.f, 0.03f, 0.01f}));
    m_jump_offset[1][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "jump_aim_hud_offset_rot", (Fvector{0.f, 2.5f, -3.f}));

    m_jump_offset[2][0].set(READ_IF_EXISTS(pSettings, r_bool, section, "jump_enabled", true), READ_IF_EXISTS(pSettings, r_float, section, "jump_transition_time", 0.35f), 0.f);
    m_jump_offset[2][1].set(READ_IF_EXISTS(pSettings, r_bool, section, "jump_aim_enabled", true), READ_IF_EXISTS(pSettings, r_float, section, "jump_aim_transition_time", 0.4f),
                            0.f);
    ////////////////////////////////////////////
    ////////////////////////////////////////////
    m_fall_offset[0][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "fall_hud_offset_pos", (Fvector{0.f, -0.05f, 0.06f}));
    m_fall_offset[1][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "fall_hud_offset_rot", (Fvector{0.f, 5.f, 0.f}));

    m_fall_offset[0][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "fall_aim_hud_offset_pos", (Fvector{0.f, 0.03f, -0.01f}));
    m_fall_offset[1][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "fall_aim_hud_offset_rot", (Fvector{0.f, -2.5f, 3.f}));
    ////////////////////////////////////////////
    ////////////////////////////////////////////
    m_landing_offset[0][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "landing_hud_offset_pos", (Fvector{0.f, -0.2f, 0.03f}));
    m_landing_offset[1][0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "landing_hud_offset_rot", (Fvector{0.f, -5.f, 10.f}));

    m_landing_offset[0][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "landing_aim_hud_offset_pos", (Fvector{0.f, -0.1f, 0.02f}));
    m_landing_offset[1][1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "landing_aim_hud_offset_rot", (Fvector{0.f, -2.5f, 5.f}));
    ////////////////////////////////////////////
    ////////////////////////////////////////////
    m_move_offset[0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "stay_hud_offset_pos", (Fvector{0.f, -0.03f, 0.f}));
    m_move_offset[1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "stay_hud_offset_rot", (Fvector{0.f, 0.5f, -3.f}));
    m_move_offset[2].set(READ_IF_EXISTS(pSettings, r_bool, section, "move_enabled", true), READ_IF_EXISTS(pSettings, r_float, section, "move_transition_time", 0.25f), 0.f);
    ////////////////////////////////////////////
    ////////////////////////////////////////////
    m_walk_offset[0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "walk_hud_offset_pos", (Fvector{-0.02f, -0.02f, -0.03f}));
    m_walk_offset[1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "walk_hud_offset_rot", (Fvector{0.f, 0.05f, -1.f}));
    m_walk_offset[2].set(READ_IF_EXISTS(pSettings, r_bool, section, "walk_enabled", true), READ_IF_EXISTS(pSettings, r_float, section, "walk_transition_time", 0.25f), 0.f);

    // Загрузка параметров инерции --#SM+# Begin--
    constexpr float PITCH_OFFSET_R = 0.0f; // Насколько сильно ствол смещается вбок (влево) при вертикальных поворотах камеры
    constexpr float PITCH_OFFSET_N = 0.0f; // Насколько сильно ствол поднимается\опускается при вертикальных поворотах камеры
    constexpr float PITCH_OFFSET_D = 0.02f; // Насколько сильно ствол приближается\отдаляется при вертикальных поворотах камеры
    constexpr float PITCH_LOW_LIMIT = -PI; // Минимальное значение pitch при использовании совместно с PITCH_OFFSET_N
    constexpr float ORIGIN_OFFSET = -0.03f; // Фактор влияния инерции на положение ствола (чем меньше, тем масштабней инерция)
    constexpr float ORIGIN_OFFSET_AIM = -0.02f; // (Для прицеливания)
    constexpr float TENDTO_SPEED = 5.f; // Скорость нормализации положения ствола
    constexpr float TENDTO_SPEED_AIM = 10.f; // (Для прицеливания)

    inertion_data.m_pitch_offset_r = READ_IF_EXISTS(pSettings, r_float, hud_sect, "pitch_offset_right", PITCH_OFFSET_R);
    inertion_data.m_pitch_offset_n = READ_IF_EXISTS(pSettings, r_float, hud_sect, "pitch_offset_up", PITCH_OFFSET_N);
    inertion_data.m_pitch_offset_d = READ_IF_EXISTS(pSettings, r_float, hud_sect, "pitch_offset_forward", PITCH_OFFSET_D);
    inertion_data.m_pitch_low_limit = READ_IF_EXISTS(pSettings, r_float, hud_sect, "pitch_offset_up_low_limit", PITCH_LOW_LIMIT);

    inertion_data.m_origin_offset = READ_IF_EXISTS(pSettings, r_float, hud_sect, "inertion_origin_offset", ORIGIN_OFFSET);
    inertion_data.m_origin_offset_aim = READ_IF_EXISTS(pSettings, r_float, hud_sect, "inertion_zoom_origin_offset", ORIGIN_OFFSET_AIM);
    inertion_data.m_tendto_speed = READ_IF_EXISTS(pSettings, r_float, hud_sect, "inertion_tendto_speed", TENDTO_SPEED);
    inertion_data.m_tendto_speed_aim = READ_IF_EXISTS(pSettings, r_float, hud_sect, "inertion_zoom_tendto_speed", TENDTO_SPEED_AIM);
    //--#SM+# End--
}

void CHudItem::PlaySound(HUD_SOUND& hud_snd, const Fvector& position, bool overlap) { HUD_SOUND::PlaySound(hud_snd, position, object().H_Root(), !!GetHUDmode(), false, overlap); }

void CHudItem::net_Destroy() { m_dwStateTime = 0; }

BOOL CHudItem::net_Spawn(CSE_Abstract* DC) { return TRUE; }

void CHudItem::renderable_Render(u32 context_id, IRenderable* root)
{
    UpdateXForm();

    const bool _hud_render = root && root->renderable_HUD() && GetHUDmode();
    if (_hud_render && !IsHidden())
        return;

    if (!object().H_Parent() || (!_hud_render && !IsHidden()))
    {
        on_renderable_Render(context_id, root);
    }
    else if (object().H_Parent())
    {
        const CInventoryOwner* owner = smart_cast<CInventoryOwner*>(object().H_Parent());
        VERIFY(owner);
        const CInventoryItem* self = smart_cast<CInventoryItem*>(this);
        if (owner->attached(self))
            on_renderable_Render(context_id, root);
    }
}

bool CHudItem::Action(s32 cmd, u32 flags)
{
    if (cmd != kWPN_LOWER)
        return false;
    if (!(flags & CMD_START))
        return false;

    auto* actor = smart_cast<CActor*>(object().H_Parent());
    if (!actor)
        return false;

    if (actor->WeaponLowered())
        actor->SetWeaponLowered(false);
    else if (CanLowerWeapon())
        actor->SetWeaponLowered(true);
    return true;
}

bool CHudItem::IsLowered() const
{
    auto* actor = smart_cast<const CActor*>(object().H_Parent());
    if (!actor)
        return false;
    if (actor->WeaponLowered())
        return true;
    if (!psActorFlags.test(AF_SPRINT_LOWER_WEAPON))
        return false;
    if (!(actor->get_state() & mcSprint) || IsZoomed())
        return false;
    return CanLowerWeapon();
}

void CHudItem::SwitchState(u32 S)
{
    SetNextState(S); // Very-very important line of code!!! :)

    if (object().Local() && !object().getDestroy())
    {
        // !!! Just single entry for given state !!!
        NET_Packet P;
        object().u_EventGen(P, GE_WPN_STATE_CHANGE, object().ID());
        P.w_u8(u8(S));
        object().u_EventSend(P);
    }
}

void CHudItem::OnEvent(NET_Packet& P, u16 type)
{
    switch (type)
    {
    case GE_WPN_STATE_CHANGE: {
        u8 S;
        P.r_u8(S);
        OnStateSwitch(u32(S), GetState());
    }
    break;
    }
}

void CHudItem::OnStateSwitch(u32 S, u32 oldState)
{
    m_dwStateTime = 0;
    SetState(S);
    if (object().Remote())
        SetNextState(S);

    if (S == eHidden)
    {
        m_nearwall_last_hud_fov = m_base_fov > 0.0f ? m_base_fov : psHUD_FOV_def;
        SprintType = false;
    }
    else if (S == eSprintStart)
        PlayAnimSprintStart();
    else if (S == eSprintEnd)
        PlayAnimSprintEnd();
    else if (S == eBore)
    {
        SetPending(TRUE);
        PlayAnimBore();
    }
    else if (S != eIdle)
        SprintType = false;

    g_player_hud->updateMovementLayerState();
}

bool CHudItem::Activate(bool now)
{
    Show(now);
    OnActiveItem();
    return true;
}

void CHudItem::Deactivate(bool now)
{
    Hide(now);
    OnHiddenItem();
}

void CHudItem::UpdateCL()
{
    m_dwStateTime += Device.dwTimeDelta;

    if (m_current_motion_def)
    {
        if (m_bStopAtEndAnimIsRunning)
        {
            const xr_vector<motion_marks>& marks = m_current_motion_def->marks;
            if (!marks.empty())
            {
                float motion_prev_time = ((float)m_dwMotionCurrTm - (float)m_dwMotionStartTm) / 1000.0f;
                float motion_curr_time = ((float)Device.dwTimeGlobal - (float)m_dwMotionStartTm) / 1000.0f;

                xr_vector<motion_marks>::const_iterator it = marks.begin();
                xr_vector<motion_marks>::const_iterator it_e = marks.end();
                for (; it != it_e; ++it)
                {
                    const motion_marks& M = (*it);
                    if (M.is_empty())
                        continue;

                    const motion_marks::interval* Iprev = M.pick_mark(motion_prev_time);
                    const motion_marks::interval* Icurr = M.pick_mark(motion_curr_time);
                    if (Iprev == nullptr && Icurr != nullptr /* || M.is_mark_between(motion_prev_time, motion_curr_time)*/)
                    {
                        OnMotionMark(m_startedMotionState, M);
                    }
                }
            }

            m_dwMotionCurrTm = Device.dwTimeGlobal;
            if (m_dwMotionCurrTm > m_dwMotionEndTm)
            {
                m_current_motion_def = nullptr;
                m_dwMotionStartTm = 0;
                m_dwMotionEndTm = 0;
                m_dwMotionCurrTm = 0;
                m_bStopAtEndAnimIsRunning = false;
                if (CGameObject* go = smart_cast<CGameObject*>(&object()))
                    CallOnAnimationEndScript(*go, HudSection().c_str(), m_current_motion.c_str(), m_startedMotionState, animation_slot());
                OnAnimationEnd(m_startedMotionState);
            }
        }
    }

    AllowHudBobbing((psActorFlags.test(AF_WEAPON_BOBBING) && allow_bobbing) || (g_actor && g_actor->PsyAuraAffect));

    TimeLockAnimation();
}

void CHudItem::OnH_A_Chield() {}

void CHudItem::OnH_B_Chield()
{
    StopCurrentAnimWithoutCallback();

    m_nearwall_last_hud_fov = m_base_fov > 0.0f ? m_base_fov : psHUD_FOV_def;
}

void CHudItem::OnH_B_Independent(bool just_before_destroy)
{
    StopHUDSounds();
    UpdateXForm();

    m_nearwall_last_hud_fov = m_base_fov > 0.0f ? m_base_fov : psHUD_FOV_def;
}

void CHudItem::OnH_A_Independent()
{
    if (HudItemData())
        g_player_hud->detach_item(this);
    StopCurrentAnimWithoutCallback();
}

void CHudItem::on_b_hud_detach() {}

void CHudItem::on_a_hud_attach()
{
    if (m_current_motion_def)
    {
        PlayHUDMotion_noCB(m_current_motion, false);
#ifdef DEBUG
        //		Msg("continue playing [%s][%d]",m_current_motion.c_str(), Device.dwFrame);
#endif // #ifdef DEBUG
    }
    else
    {
#ifdef DEBUG
        //		Msg("no active motion");
#endif // #ifdef DEBUG
    }
}

u32 CHudItem::PlayHUDMotion(const char* M, const bool bMixIn, const u32 state, const bool randomAnim, float speed)
{
    auto Wpn = g_player_hud->attached_item(0);
    auto Det = g_player_hud->attached_item(1);

    if (Det && Det->m_parent_hud_item != this && Wpn && Wpn->m_parent_hud_item == this && (smart_cast<CWeapon*>(this) || smart_cast<CMissile*>(this)) &&
        Det->m_parent_hud_item->GetState() == eIdle)
    {
        if (strstr(M, "anm_") && !strstr(M, "idle"))
        {
            // с айдловыми анимациями слишком много багов
            string128 det_anm_name;
            xr_strconcat(det_anm_name, "anm_lefthand_", Det->m_parent_hud_item->world_sect.c_str(), "_wpn_", M + 4);
            if (Det->m_parent_hud_item->AnimationExist(det_anm_name))
                Det->m_parent_hud_item->PlayHUDMotion(det_anm_name, true, Det->m_parent_hud_item->GetState());
        }
    }

    shared_str motion = M;
    bool mix_in = bMixIn;
    u32 motion_state = state;
    float motion_speed = speed;

    if (HudItemData())
    {
        if (CGameObject* go = smart_cast<CGameObject*>(&object()))
        {
            CallPlayHUDMotionScript(motion, mix_in, motion_state, motion_speed, *go);
            if (!xr_strcmp(*motion, "$cancel"))
                return 0;
        }
    }

    // Msg("~~[%s] Playing motion [%s] for [%s]", __FUNCTION__, M.c_str(), HudSection().c_str());
    u32 anim_time = PlayHUDMotion_noCB(*motion, mix_in, randomAnim, motion_speed);
    if (anim_time > 0)
    {
        m_bStopAtEndAnimIsRunning = true;
        m_dwMotionStartTm = Device.dwTimeGlobal;
        m_dwMotionCurrTm = m_dwMotionStartTm;
        m_dwMotionEndTm = m_dwMotionStartTm + anim_time;
        m_startedMotionState = motion_state;
    }
    else
        m_bStopAtEndAnimIsRunning = false;

    return anim_time;
}

u32 CHudItem::PlayHUDMotion(std::initializer_list<const char*> Ms, const bool bMixIn, const u32 state, const bool randomAnim, float speed)
{
    for (const auto* M : Ms)
        if (AnimationExist(M))
            return PlayHUDMotion(M, bMixIn, state, randomAnim, speed);
    /*
    xr_string dbg_anim_name;
    for (const auto* M : Ms) {
        dbg_anim_name += M;
        dbg_anim_name += ", ";
    }
    Msg("~~[%s] Motions [%s] not found for [%s]", __FUNCTION__, dbg_anim_name.c_str(), HudSection().c_str());
    */
    return 0;
}

u32 CHudItem::PlayHUDMotion_noCB(const shared_str& motion_name, const bool bMixIn, const bool randomAnim, float speed)
{
    m_current_motion = motion_name;

    if (HudItemData())
    {
        return HudItemData()->anim_play(motion_name, bMixIn, m_current_motion_def, randomAnim, speed);
    }
    else
    {
        return g_player_hud->motion_length(motion_name, HudSection(), m_current_motion_def, speed);
    }
}

void CHudItem::StopCurrentAnimWithoutCallback()
{
    m_dwMotionStartTm = 0;
    m_dwMotionEndTm = 0;
    m_dwMotionCurrTm = 0;
    m_bStopAtEndAnimIsRunning = false;
    m_current_motion_def = nullptr;
    m_dwStateTime = 0;
}

void CHudItem::ResetHudAfterScriptAnim()
{
    StopCurrentAnimWithoutCallback();
    SprintType = false;
    if (GetState() == eSprintStart || GetState() == eSprintEnd || GetState() == eShowing)
    {
        SetState(eIdle);
        SetNextState(eIdle);
    }
    if (GetState() == eIdle)
        PlayAnimIdle();
}

BOOL CHudItem::GetHUDmode()
{
    if (object().H_Parent())
    {
        CActor* A = smart_cast<CActor*>(object().H_Parent());
        return (A && A->HUDview() && HudItemData());
    }
    else
        return FALSE;
}

void CHudItem::PlayBlendAnm(LPCSTR name, float speed, float power, bool stop_old)
{
    u8 part = (object().cast_weapon()->IsZoomed() ? 2 : (g_player_hud->attached_item(1) ? 0 : 2));

    if (stop_old)
        g_player_hud->StopBlendAnm(name, true);
    g_player_hud->PlayBlendAnm(name, part, speed, power, false);
}

void CHudItem::PlayAnimIdle()
{
    if (TryPlayAnimIdle())
        return;

    auto wpn = smart_cast<CWeapon*>(this);
    PlayHUDMotion({(wpn && wpn->IsMisfire()) ?
                       "anm_idle_jammed" :
                       ((wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ? "anm_idle_empty" : "nullptr"),
                   "anim_idle", "anm_idle"},
                  true, GetState());
}

void CHudItem::PlayAnimSprintStart()
{
    auto wpn = smart_cast<CWeapon*>(this);
    string128 guns_sprint_start_anm;
    xr_strconcat(guns_sprint_start_anm, "anm_idle_sprint_start",
                 (wpn && wpn->IsMisfire()) ?
                     "_jammed" :
                     ((wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ? "_empty" : ""),
                 (wpn && wpn->IsGrenadeLauncherAttached()) ? (wpn && wpn->IsGrenadeMode() ? "_g" : "_w_gl") : "");
    if (AnimationExist(guns_sprint_start_anm))
        PlayHUDMotion(guns_sprint_start_anm, true, GetState());
    else
    {
        SprintType = true;
        SwitchState(eIdle);
    }
}

void CHudItem::PlayAnimSprintEnd()
{
    auto wpn = smart_cast<CWeapon*>(this);
    string128 guns_sprint_end_anm;
    xr_strconcat(guns_sprint_end_anm, "anm_idle_sprint_end",
                 (wpn && wpn->IsMisfire()) ?
                     "_jammed" :
                     ((wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ? "_empty" : ""),
                 (wpn && wpn->IsGrenadeLauncherAttached()) ? (wpn && wpn->IsGrenadeMode() ? "_g" : "_w_gl") : "");
    if (AnimationExist(guns_sprint_end_anm))
        PlayHUDMotion(guns_sprint_end_anm, true, GetState());
    else
    {
        SprintType = false;
        SwitchState(eIdle);
    }
}

bool CHudItem::TryPlayAnimIdle()
{
    if (!IsZoomed() || !smart_cast<CWeapon*>(this))
    {
        if (auto pActor = smart_cast<CActor*>(object().H_Parent()))
        {
            const u32 State = pActor->get_state();
            if (State & mcSprint)
            {
                if (IsLowered())
                {
                    SprintType = false;
                    return false;
                }
                if (!SprintType)
                {
                    SwitchState(eSprintStart);
                    return true;
                }
                PlayAnimIdleSprint();
                return true;
            }
            else if (SprintType)
            {
                SwitchState(eSprintEnd);
                return true;
            }
            else if ((State & mcAnyMove) && AnmIdleMovingAllowed())
            {
                if (!(State & mcCrouch))
                {
                    if (State & mcAccel) // Ходьба медленная (SHIFT)
                        PlayAnimIdleMovingSlow();
                    else
                        PlayAnimIdleMoving();
                    return true;
                }
                else if (State & mcAccel) // Ходьба в присяде (CTRL+SHIFT)
                {
                    PlayAnimIdleMovingCrouchSlow();
                    return true;
                }
                else
                {
                    PlayAnimIdleMovingCrouch();
                    return true;
                }
            }
        }
    }
    return false;
}

bool CHudItem::HasBoreAnim() const
{
    const auto* wpn = smart_cast<const CWeapon*>(this);
    if (wpn && wpn->IsMisfire() && AnimationExist("anm_bore_jammed"))
        return true;
    if (wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode())) && AnimationExist("anm_bore_empty"))
        return true;
    return AnimationExist("anm_bore");
}

void CHudItem::PlayAnimBore()
{
    auto wpn = smart_cast<CWeapon*>(this);
    PlayHUDMotion({(wpn && wpn->IsMisfire()) ? "anm_bore_jammed" : "nullptr",
                   (wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ? "anm_bore_empty" : "nullptr",
                   "anm_bore"},
                  true, GetState());
}

bool CHudItem::AnimationExist(const char* anim_name) const
{
    if (HudItemData())
    {
        string256 anim_name_r;
        bool is_16x9 = UI()->is_widescreen();
        u16 attach_place_idx = HudItemData()->m_attach_place_idx;
        xr_sprintf(anim_name_r, "%s%s", anim_name, (attach_place_idx == 1 && is_16x9) ? "_16x9" : "");
        player_hud_motion* anm = HudItemData()->find_motion(anim_name_r);
        if (anm)
            return true;
    }
    else // Third person
    {
        const CMotionDef* temp_motion_def;
        if (g_player_hud->motion_length(anim_name, HudSection(), temp_motion_def) > 100)
            return true;
    }
#ifdef DEBUG
    Msg("~ [WARNING] ------ Animation [%s] does not exist in [%s]", anim_name, HudSection().c_str());
#endif
    return false;
}

void CHudItem::PlayAnimIdleMoving()
{
    auto wpn = smart_cast<CWeapon*>(this);
    PlayHUDMotion(
        {(wpn && wpn->IsMisfire()) ?
             "anm_idle_moving_jammed" :
             ((wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ? "anm_idle_moving_empty" : "nullptr"),
         "anm_idle_moving", "anm_idle", "anim_idle_moving", "anim_idle"},
        true, GetState());
}

void CHudItem::PlayAnimIdleMovingSlow()
{
    auto wpn = smart_cast<CWeapon*>(this);
    PlayHUDMotion(
        {(wpn && wpn->IsMisfire()) ?
             "anm_idle_moving_slow_jammed" :
             ((wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ? "anm_idle_moving_slow_empty" : "nullptr"),
         "anm_idle_moving_slow", "anm_idle_moving_slow", "anm_idle", "anim_idle_moving", "anim_idle"},
        true, GetState());
}

void CHudItem::PlayAnimIdleMovingCrouch()
{
    auto wpn = smart_cast<CWeapon*>(this);
    PlayHUDMotion({(wpn && wpn->IsMisfire()) ?
                       "anm_idle_moving_crouch_jammed" :
                       ((wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ? "anm_idle_moving_crouch_empty" :
                                                                                                                                                    "nullptr"),
                   "anm_idle_moving_crouch", "anm_idle_moving", "anm_idle", "anim_idle_moving", "anim_idle"},
                  true, GetState());
}

void CHudItem::PlayAnimIdleMovingCrouchSlow()
{
    auto wpn = smart_cast<CWeapon*>(this);
    PlayHUDMotion({(wpn && wpn->IsMisfire()) ? "anm_idle_moving_crouch_slow_jammed" :
                                               ((wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ?
                                                    "anm_idle_moving_crouch_slow_empty" :
                                                    "nullptr"),
                   "anm_idle_moving_crouch_slow", "anm_idle_moving_crouch", "anm_idle_moving", "anm_idle", "anim_idle_moving", "anim_idle"},
                  true, GetState());
}

void CHudItem::PlayAnimIdleSprint()
{
    auto wpn = smart_cast<CWeapon*>(this);
    PlayHUDMotion(
        {(wpn && wpn->IsMisfire()) ?
             "anm_idle_sprint_jammed" :
             ((wpn && ((wpn->GetAmmoElapsed() == 0 && !wpn->IsGrenadeMode()) || (wpn->GetAmmoElapsed2() == 0 && wpn->IsGrenadeMode()))) ? "anm_idle_sprint_empty" : "nullptr"),
         "anm_idle_sprint", "anm_idle", "anim_idle_sprint", "anim_idle"},
        true, GetState());
}

bool CHudItem::NeedBlendAnm()
{
    u32 state = GetState();
    return (state != eIdle && state != eHidden);
}

void CHudItem::OnMovementChanged(ACTOR_DEFS::EMoveCommand cmd)
{
    if (GetState() == eIdle && !m_bStopAtEndAnimIsRunning)
    {
        PlayAnimIdle();
        ResetSubStateTime();
    }
}

attachable_hud_item* CHudItem::HudItemData() const
{
    attachable_hud_item* hi = nullptr;
    if (!g_player_hud)
        return hi;

    hi = g_player_hud->attached_item(0);
    if (hi && hi->m_parent_hud_item == this)
        return hi;

    hi = g_player_hud->attached_item(1);
    if (hi && hi->m_parent_hud_item == this)
        return hi;

    return nullptr;
}

bool CHudItem::used_cop_fire_point() const
{
    auto hd = HudItemData();
    return hd && hd->m_measures.useCopFirePoint;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// Сделано на базе увиденного в старом скрипте от Shoker.
// Перевёл его в движок и доработал под современные реалии для OGSR Engine: KRodin
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// TODO: Желательно бы сделать визуальную настройку всех этих офсетов через hud_adjust
// TODO: Придумать более годный способ получения полиции и направления для коллизии болтов, детекторов, биноклей и ножей. У стволов есть shoot_point - там легко считать от него, в
// отличие от.
// TODO: Придумать какой-то способ получения нужной позиции для рейтрейса. Сейчас сделал не оптиматьно, по сути худ считается два раза за фрейм (не полностью, но такое решение всё
// равно выглядит плохо)
//              Эти костыли для двойного рассчета можно найти по skip_updated_frame, need_update_collision
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
bool CHudItem::CollisionAllowed() const
{
    // Если выкл реалистичный прицел или у ствола ТЧ-стайл фейр поинт или ствол в режиме зума - коллизия работать не будет.
    return m_nearwall_on && psHUD_Flags.test(HUD_CROSSHAIR_HARD) && used_cop_fire_point();
}

void CHudItem::UpdateCollision(Fmatrix& trans)
{
    const bool lowered = IsLowered();
    if (!CollisionAllowed() && !lowered)
        return;

    skip_updated_frame = Device.dwFrame;

    float dist_coef{};
    if (CollisionAllowed() && !lowered)
    {
        collide::rq_result RQ{nullptr, m_nearwall_dist_max * 1.1f, -1};
        const collide::ray_defs RD{GetPositionForCollision(), GetDirectionForCollision(), RQ.range, CDB::OPT_CULL, collide::rqtBoth};
        collide::rq_results RQR;

        Level().ObjectSpace.RayQuery(
            RQR, RD,
            [](collide::rq_result& result, LPVOID params) {
                // Копипаст из  CHUDTarget
                auto RQ = reinterpret_cast<collide::rq_result*>(params);

                if (result.O)
                {
                    if (auto* e = smart_cast<CEntityAlive*>(result.O); e && e->g_Alive())
                        return TRUE;

                    *RQ = result;
                    return FALSE;
                }

                CDB::TRI* T = Level().ObjectSpace.GetStaticTris() + result.element;
                SGameMtl* mtl = GMLib.GetMaterialByIdx(T->material);
                if (mtl->Flags.is(SGameMtl::flPassable))
                    return TRUE;

                *RQ = result;
                return FALSE;
            },
            &RQ, nullptr, Level().CurrentEntity());

        saved_rq_range = RQ.range;
        clamp(RQ.range, m_nearwall_dist_min, RQ.range);

        if (RQ.range <= m_nearwall_dist_max)
            dist_coef = 1.f - (RQ.range - m_nearwall_dist_min) / (m_nearwall_dist_max - m_nearwall_dist_min);
    }

    const float offset_speed = (m_nearwall_hud_offset_speed > EPS) ? m_nearwall_hud_offset_speed : 0.1f;
    const float fStepPerUpd = Device.fTimeDelta / offset_speed; // Величина изменение фактора смещения коллизии худа

    Fvector curr_offs, curr_rot;
    if (lowered)
    {
        curr_offs = {};
        curr_rot = {};
    }
    else
    {
        curr_offs = Fvector{}.mul(m_nearwall_target_hud_offset, dist_coef);
        curr_rot = Fvector{}.mul(m_nearwall_target_hud_rotate, dist_coef);
        curr_offs.mul(!IsZoomed());
        curr_rot.mul(!IsZoomed());
    }

    if (!curr_offs.similar(m_nearwall_last_pos, EPS))
        m_nearwall_last_pos.lerp(m_nearwall_last_pos, curr_offs, fStepPerUpd);

    if (!curr_rot.similar(m_nearwall_last_rot, EPS))
        m_nearwall_last_rot.lerp(m_nearwall_last_rot, curr_rot, fStepPerUpd);

    Fmatrix hud_rotation;
    hud_rotation.identity();
    hud_rotation.rotateX(m_nearwall_last_rot.x);

    Fmatrix hud_rotation_y;
    hud_rotation_y.identity();
    hud_rotation_y.rotateY(m_nearwall_last_rot.y);
    hud_rotation.mulA_43(hud_rotation_y);

    hud_rotation_y.identity();
    hud_rotation_y.rotateZ(m_nearwall_last_rot.z);
    hud_rotation.mulA_43(hud_rotation_y);

    hud_rotation.translate_over(m_nearwall_last_pos);
    trans.mulB_43(hud_rotation);
}
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

struct SBodycamBarrelWristState
{
    Fvector wristRot{0.f, 0.f, 0.f};
    Fvector wristArcOffset{0.f, 0.f, 0.f};
    float lateralEnergy = 0.f;
    float zoomBlend = 0.f;
    bool valid = false;
};

SBodycamBarrelWristState g_bodycamBarrelWrist{};

void CHudItem::UpdateInertion(Fmatrix& trans)
{
    extern int g_freeaim_enabled;
    if ((!g_freeaim_enabled && !HudInertionEnabled()) || !HudInertionAllowed())
    {
        g_bodycamBarrelWrist.valid = false;
        return;
    }

    extern float g_freeaim_wpn_sway;
    extern float g_freeaim_wpn_max_angle;
    extern float g_freeaim_wpn_speed;
    extern float g_freeaim_wpn_damping;
    extern float g_freeaim_wpn_ads_mult;

    if (g_freeaim_enabled)
    {
        auto HashGrad1D = [](int i, u32 seed) -> float {
            u32 n = static_cast<u32>(i) * 1597334677u ^ (seed * 3812015801u);
            n = (n << 13) ^ n;
            const u32 m = n * (n * n * 15731u + 789221u) + 1376312589u;
            return 1.0f - static_cast<float>(m & 0x7fffffffu) / 1073741824.0f;
        };

        auto ValueNoise1D = [&](float x, u32 seed) -> float {
            const int xi = iFloor(x);
            const float xf = x - static_cast<float>(xi);
            const float u = xf * xf * xf * (xf * (xf * 6.0f - 15.0f) + 10.0f);
            const float a = HashGrad1D(xi, seed);
            const float b = HashGrad1D(xi + 1, seed);
            return a + (b - a) * u;
        };

        auto FbmNoise1D = [&](float t, u32 seed) -> float {
            const float o1 = ValueNoise1D(t, seed) * 0.62f;
            const float o2 = ValueNoise1D(t * 2.371f + 17.3f, seed + 101u) * 0.26f;
            const float o3 = ValueNoise1D(t * 5.813f + 41.7f, seed + 211u) * 0.12f;
            return o1 + o2 + o3;
        };

        struct AsymSpring3D
        {
            Fvector pos{0.f, 0.f, 0.f};
            Fvector vel{0.f, 0.f, 0.f};

            void Reset()
            {
                pos.set(0.f, 0.f, 0.f);
                vel.set(0.f, 0.f, 0.f);
            }

            void Update(const Fvector& target, float dt, float swingEnergy, float omegaAccel, float zetaAccel, float omegaOvershoot, float zetaOvershoot, float omegaReturn,
                        float zetaReturn, float omegaReverse, float zetaReverse)
            {
                const int steps = std::max(1, iCeil(dt / 0.008f));
                const float subDt = dt / static_cast<float>(steps);
                const float energyRelease = std::clamp(swingEnergy, 0.f, 1.f);

                auto SolveRadialXY = [&](float& px, float& py, float& vx, float& vy, float tx, float ty) {
                    const float tgtMag = _sqrt(tx * tx + ty * ty);
                    const float posMag = _sqrt(px * px + py * py);
                    const float dotTP = tx * px + ty * py;
                    const float radialOutVel = (posMag > 0.0001f) ? ((px * vx + py * vy) / posMag) : 0.f;
                    const float errOut = (posMag > 0.0001f) ? (((tx - px) * px + (ty - py) * py) / posMag) : tgtMag;

                    const bool isReversing = (tgtMag > 0.003f) && (posMag > 0.003f) && (dotTP < -0.15f * tgtMag * posMag);
                    const bool pastTarget = (posMag > tgtMag + 0.001f) && (radialOutVel > 0.f) && (errOut < 0.f);
                    const bool isSettling = !isReversing && ((tgtMag < posMag * 0.92f) || pastTarget);
                    const bool isOvershooting = isSettling && (radialOutVel > 0.f);

                    float omega = omegaAccel;
                    float zeta = zetaAccel;

                    if (isReversing)
                    {
                        omega = omegaReverse;
                        zeta = zetaReverse;
                    }
                    else if (isOvershooting)
                    {
                        omega = omegaOvershoot;
                        zeta = std::max(0.26f, zetaOvershoot - energyRelease * 0.16f);
                    }
                    else if (isSettling)
                    {
                        omega = omegaReturn;
                        zeta = std::max(0.76f, zetaReturn);
                    }

                    const float k = omega * omega;
                    const float c = 2.0f * zeta * omega;

                    vx += (((tx - px) * k) - (vx * c)) * subDt;
                    vy += (((ty - py) * k) - (vy * c)) * subDt;
                    px += vx * subDt;
                    py += vy * subDt;

                    const float velMag = _sqrt(vx * vx + vy * vy);
                    if (tgtMag < 0.0001f && _sqrt(px * px + py * py) < 0.00004f && velMag < 0.0004f)
                    {
                        px = 0.f;
                        py = 0.f;
                        vx = 0.f;
                        vy = 0.f;
                    }
                };

                auto SolveAxisZ = [&](float& p, float& v, float tgt) {
                    const float err = tgt - p;
                    const float absTgt = _abs(tgt);
                    const float absPos = _abs(p);

                    const bool isReversing = (absTgt > 0.002f) && (absPos > 0.002f) && ((tgt * p) < 0.f);
                    const bool pastTarget = (absPos > absTgt + 0.0005f) && (((p - tgt) * v) > 0.f);
                    const bool isSettling = !isReversing && ((absTgt < absPos * 0.92f) || pastTarget);
                    const bool isOvershooting = isSettling && (((p - tgt) * v) > 0.f);

                    float omega = omegaAccel;
                    float zeta = zetaAccel;

                    if (isReversing)
                    {
                        omega = omegaReverse;
                        zeta = zetaReverse;
                    }
                    else if (isOvershooting)
                    {
                        omega = omegaOvershoot;
                        zeta = std::max(0.28f, zetaOvershoot - energyRelease * 0.14f);
                    }
                    else if (isSettling)
                    {
                        omega = omegaReturn;
                        zeta = std::max(0.76f, zetaReturn);
                    }

                    const float k = omega * omega;
                    const float c = 2.0f * zeta * omega;

                    v += ((err * k) - (v * c)) * subDt;
                    p += v * subDt;

                    if (absTgt < 0.0001f && _abs(p) < 0.00004f && _abs(v) < 0.0004f)
                    {
                        p = 0.f;
                        v = 0.f;
                    }
                };

                for (int step = 0; step < steps; ++step)
                {
                    SolveRadialXY(pos.x, pos.y, vel.x, vel.y, target.x, target.y);
                    SolveAxisZ(pos.z, vel.z, target.z);
                }
            }
        };

        auto ClampEllipticalXY = [](float& x, float& y, float maxX, float maxY) {
            if (maxX <= EPS || maxY <= EPS)
            {
                x = 0.f;
                y = 0.f;
                return;
            }
            const float nx = x / maxX;
            const float ny = y / maxY;
            const float norm = _sqrt(nx * nx + ny * ny);
            if (norm > 1.0f)
            {
                const float inv = 1.0f / norm;
                x *= inv;
                y *= inv;
            }
        };

        struct MouseWeaponPhysics
        {
            bool initialized = false;
            u16 itemId = u16(-1);
            float timeAccum = 0.f;
            float noisePhase = 0.f;
            float exertionEnergy = 0.f;
            float flickEnergy = 0.f;
            float reversalEnergy = 0.f;
            float strafeVel = 0.f;
            float strafeAccel = 0.f;
            float aimLeadYaw = 0.f;
            float aimLeadPitch = 0.f;
            Fvector prevCamDir{0.f, 0.f, 1.f};
            float prevYawVel = 0.f;
            float prevPitchVel = 0.f;
            float smoothYawVel = 0.f;
            float smoothPitchVel = 0.f;

            AsymSpring3D armSpring;
            AsymSpring3D wristSpring;

            void Reset(const Fvector& camDir, u16 id)
            {
                initialized = true;
                itemId = id;
                timeAccum = 0.f;
                noisePhase = static_cast<float>(id % 97) * 3.17f;
                exertionEnergy = 0.f;
                flickEnergy = 0.f;
                reversalEnergy = 0.f;
                strafeVel = 0.f;
                strafeAccel = 0.f;
                aimLeadYaw = 0.f;
                aimLeadPitch = 0.f;
                prevCamDir = camDir;
                prevYawVel = 0.f;
                prevPitchVel = 0.f;
                smoothYawVel = 0.f;
                smoothPitchVel = 0.f;
                armSpring.Reset();
                wristSpring.Reset();
            }
        };

        static xr_map<const CHudItem*, MouseWeaponPhysics> s_mouseWpnPhysics;

        const float dt = Device.fTimeDelta;
        if (dt <= EPS)
            return;

        float simDt = dt;
        clamp(simDt, 0.0001f, 0.05f);

        Fvector curDir = Device.vCameraDirection;
        curDir.normalize_safe();

        const u16 currentId = object().ID();
        auto& phys = s_mouseWpnPhysics[this];
        if (!phys.initialized || phys.itemId != currentId || dt > 0.25f)
            phys.Reset(curDir, currentId);

        phys.timeAccum += simDt;
        phys.noisePhase += simDt;

        // 1. Velocidade angular da câmera
        Fvector diffDir;
        diffDir.sub(curDir, phys.prevCamDir);
        phys.prevCamDir = curDir;

        float yawVel = diffDir.dotproduct(trans.i) / simDt;
        float pitchVel = diffDir.dotproduct(trans.j) / simDt;
        clamp(yawVel, -32.f, 32.f);
        clamp(pitchVel, -32.f, 32.f);

        float targetStrafeVel = 0.f;
        bool isSprinting = false;
        if (const CActor* pActor = smart_cast<const CActor*>(object().H_Parent()))
        {
            const u32 mstate = pActor->MovingState();
            if (mstate & mcLStrafe)
                targetStrafeVel -= 1.0f;
            if (mstate & mcRStrafe)
                targetStrafeVel += 1.0f;
            if (mstate & mcSprint)
            {
                targetStrafeVel *= 0.35f;
                isSprinting = true;
            }
        }

        const float prevStrafeVel = phys.strafeVel;
        const float strafeAlpha = std::clamp(1.0f - expf(-8.5f * simDt), 0.f, 1.f);
        phys.strafeVel += (targetStrafeVel - phys.strafeVel) * strafeAlpha;
        if (_abs(phys.strafeVel) < 0.0005f && fis_zero(targetStrafeVel))
            phys.strafeVel = 0.f;

        const float rawStrafeAccel = (phys.strafeVel - prevStrafeVel) / simDt;
        phys.strafeAccel += (std::clamp(rawStrafeAccel, -12.f, 12.f) - phys.strafeAccel) * std::clamp(1.0f - expf(-18.0f * simDt), 0.f, 1.f);

        const float turnActivity = _sqrt(yawVel * yawVel + pitchVel * pitchVel);
        const float baseGain = 1.0f + 0.14f * std::min(turnActivity, 10.f);
        const float flickExcess = std::clamp((turnActivity - 3.5f) / 11.5f, 0.f, 1.5f);
        const float nlGain = baseGain + (flickExcess * flickExcess * 0.85f);
        const float nlYawVel = yawVel * nlGain;
        const float nlPitchVel = pitchVel * nlGain;

        float yawAccel = (yawVel - phys.prevYawVel) / simDt;
        float pitchAccel = (pitchVel - phys.prevPitchVel) / simDt;
        clamp(yawAccel, -220.f, 220.f);
        clamp(pitchAccel, -220.f, 220.f);

        const float velTrackAlpha = std::clamp(1.0f - expf(-8.5f * simDt), 0.f, 1.f);
        const float oppDot = -(nlYawVel * phys.smoothYawVel + nlPitchVel * phys.smoothPitchVel);
        if (oppDot > 0.25f)
        {
            const float revImpulse = std::clamp(oppDot * 0.18f, 0.f, 1.f);
            phys.reversalEnergy = std::max(phys.reversalEnergy, revImpulse);
        }
        phys.reversalEnergy *= expf(-7.0f * simDt);
        phys.smoothYawVel += (nlYawVel - phys.smoothYawVel) * velTrackAlpha;
        phys.smoothPitchVel += (nlPitchVel - phys.smoothPitchVel) * velTrackAlpha;

        phys.prevYawVel = yawVel;
        phys.prevPitchVel = pitchVel;

        const float exertionInput = (isSprinting ? 0.55f : 0.f) + _abs(phys.strafeVel) * 0.22f + std::min(turnActivity, 6.f) * 0.08f;
        phys.exertionEnergy = std::clamp(phys.exertionEnergy * expf(-0.45f * simDt) + exertionInput * simDt, 0.f, 1.f);

        const float swingInput = std::max(0.f, turnActivity - 0.65f);
        const float flickAttack = std::clamp(1.0f - expf(-16.5f * simDt), 0.f, 1.f);
        const float flickDecay = std::clamp(1.0f - expf(-2.5f * simDt), 0.f, 1.f);
        if (swingInput > 0.f)
            phys.flickEnergy += (std::clamp(swingInput * 0.115f, 0.f, 1.f) - phys.flickEnergy) * flickAttack;
        else
            phys.flickEnergy += (0.f - phys.flickEnergy) * flickDecay;
        clamp(phys.flickEnergy, 0.f, 1.f);

        const float leadDecay = expf(-(4.2f + 2.4f * phys.reversalEnergy) * simDt);
        const float maxLeadYaw = 0.56f + 0.34f * phys.flickEnergy;
        const float maxLeadPitch = 0.58f + 0.36f * phys.flickEnergy;
        phys.aimLeadYaw = std::clamp(phys.aimLeadYaw * leadDecay + nlYawVel * simDt * 0.82f, -maxLeadYaw, maxLeadYaw);
        phys.aimLeadPitch = std::clamp(phys.aimLeadPitch * leadDecay + nlPitchVel * simDt * 0.88f, -maxLeadPitch, maxLeadPitch);

        // 2. Diferenciação ergonômica entre armas curtas (1 mão) e armas longas (2 mãos + peso)
        CWeapon* wpn = smart_cast<CWeapon*>(this);
        float zoomBlend = wpn ? wpn->GetZRotatingFactor() : (IsZoomed() ? 1.0f : 0.0f);
        clamp(zoomBlend, 0.f, 1.f);
        const bool isStrictOptic = wpn && (wpn->Is3dssEnabled() || wpn->UseScopeTexture());

        const float wpnWeight = std::max(0.25f, item().Weight());
        const bool isOneHanded = (!wpn) || wpn->IsSingleHanded();

        float ergoRotGain = 1.00f;
        float ergoMaxAngle = 1.00f;
        float ergoArmGain = 1.00f;
        float ergoSpeed = 1.02f;
        float weightFactor = 0.f;

        if (!isOneHanded)
        {
            // SMG leve (~2.2 kg) -> 0.0 | Fuzil/Escopeta (~3.6 kg) -> 0.37 | Sniper/LMG (~5.5+ kg) -> 0.87+
            weightFactor = std::clamp((wpnWeight - 2.2f) / 3.8f, 0.f, 1.f);
            ergoRotGain = 0.62f - 0.24f * weightFactor;
            ergoMaxAngle = 0.52f - 0.24f * weightFactor;
            ergoArmGain = 0.88f - 0.16f * weightFactor;
            ergoSpeed = 0.94f - 0.16f * weightFactor;
        }

        const float power = GetInertionPowerFactor();
        const float adsMult = 1.0f + (g_freeaim_wpn_ads_mult - 1.0f) * zoomBlend;
        const float posScale = (1.0f - (isStrictOptic ? 0.88f : 0.62f) * zoomBlend) * power * g_freeaim_wpn_sway * adsMult * ergoArmGain;
        const float rotScale = (1.0f - (isStrictOptic ? 0.85f : 0.52f) * zoomBlend) * power * g_freeaim_wpn_sway * adsMult * ergoRotGain;

        // 3. Ruído procedural sutil (postura + micro-tremor muscular)
        const float tSlow = phys.noisePhase * (0.42f + 0.18f * phys.exertionEnergy);
        const float tFast = phys.noisePhase * (2.65f + 1.35f * phys.exertionEnergy);

        const float postureNoiseX = FbmNoise1D(tSlow, 11u);
        const float postureNoiseY = FbmNoise1D(tSlow + 7.3f, 23u);
        const float postureNoiseZ = FbmNoise1D(tSlow + 13.9f, 37u);

        const float tremorNoiseX = FbmNoise1D(tFast, 53u);
        const float tremorNoiseY = FbmNoise1D(tFast + 5.1f, 71u);
        const float tremorNoiseRoll = FbmNoise1D(tFast * 0.85f + 11.4f, 97u);

        const float adsNoiseDamp = 1.0f - (isStrictOptic ? 0.86f : 0.62f) * zoomBlend;
        const float loadTremorMult = (1.0f + 0.65f * weightFactor + 1.15f * phys.exertionEnergy) * adsNoiseDamp;
        const float kineticDisturb = (phys.flickEnergy * 0.55f + phys.reversalEnergy * 0.75f) * adsNoiseDamp;

        // 4. Deslocamento radial do braço/ombro
        const float armFlickMult = 1.0f + 0.35f * phys.flickEnergy;
        const float maxArmX = 0.036f * armFlickMult * (1.0f - 0.62f * zoomBlend) * g_freeaim_wpn_max_angle * adsMult * ergoArmGain;
        const float maxArmY = 0.034f * armFlickMult * (1.0f - 0.62f * zoomBlend) * g_freeaim_wpn_max_angle * adsMult * ergoArmGain;
        const float maxArmZ = 0.048f * armFlickMult * (1.0f - 0.62f * zoomBlend) * g_freeaim_wpn_max_angle * adsMult * ergoArmGain;

        const float radialSpeed = turnActivity * nlGain;
        const float arcTuckZ = -radialSpeed * 0.0024f;

        Fvector armTarget;
        armTarget.x = (+nlYawVel * 0.0032f + phys.aimLeadYaw * 0.018f - phys.strafeVel * 0.009f) * posScale + postureNoiseX * 0.0022f * adsNoiseDamp;
        armTarget.y = (+nlPitchVel * 0.0031f + phys.aimLeadPitch * 0.017f) * posScale + postureNoiseY * 0.0020f * adsNoiseDamp;
        armTarget.z = arcTuckZ * posScale + postureNoiseZ * 0.0018f * adsNoiseDamp;

        ClampEllipticalXY(armTarget.x, armTarget.y, maxArmX, maxArmY);
        clamp(armTarget.z, -maxArmZ, maxArmZ * 0.5f);

        const float armOmegaAccel = (8.8f + 5.2f * zoomBlend) * g_freeaim_wpn_speed * ergoSpeed;
        const float armZetaAccel = (0.76f + 0.14f * zoomBlend) * g_freeaim_wpn_damping;
        const float armOmegaOvershoot = (7.4f + 5.8f * zoomBlend) * g_freeaim_wpn_speed * ergoSpeed;
        const float armZetaOvershoot = (0.48f + 0.34f * zoomBlend) * g_freeaim_wpn_damping;
        const float armOmegaReturn = (10.6f + 5.4f * zoomBlend) * g_freeaim_wpn_speed * ergoSpeed;
        const float armZetaReturn = (0.90f + 0.06f * zoomBlend) * g_freeaim_wpn_damping;
        const float armOmegaReverse = (12.8f + 5.5f * zoomBlend) * g_freeaim_wpn_speed * ergoSpeed;
        const float armZetaReverse = (0.74f + 0.14f * zoomBlend) * g_freeaim_wpn_damping;

        phys.armSpring.Update(armTarget, simDt, phys.flickEnergy * 0.75f, armOmegaAccel, armZetaAccel, armOmegaOvershoot, armZetaOvershoot, armOmegaReturn, armZetaReturn,
                              armOmegaReverse, armZetaReverse);

        ClampEllipticalXY(phys.armSpring.pos.x, phys.armSpring.pos.y, maxArmX * 1.35f, maxArmY * 1.35f);
        clamp(phys.armSpring.pos.z, -maxArmZ * 1.35f, maxArmZ * 0.7f);

        // 5. Rotação procedural do conjunto arma + mãos em torno do pulso/empunhadura
        const float lateralSweepIntensity = std::clamp(turnActivity * 0.22f + _abs(phys.strafeVel) * 0.45f, 0.f, 1.35f);
        const float strafeBarrelYaw = (+phys.strafeVel * 0.050f + phys.strafeAccel * 0.0040f) * rotScale;

        const float flickWhipMult = 1.0f + (isOneHanded ? 0.52f : 0.30f) * phys.flickEnergy;
        const float noiseYawPerturb = (postureNoiseX * 0.011f + tremorNoiseX * 0.0065f * loadTremorMult + tremorNoiseRoll * 0.020f * kineticDisturb);
        const float noisePitchPerturb = (postureNoiseY * 0.012f + tremorNoiseY * 0.0070f * loadTremorMult + tremorNoiseX * 0.024f * kineticDisturb);

        const float targetYaw = ((-nlYawVel * 0.180f - phys.aimLeadYaw * 1.12f) * flickWhipMult - yawAccel * 0.0016f) * rotScale + strafeBarrelYaw + noiseYawPerturb;
        const float targetPitch = ((-nlPitchVel * 0.190f - phys.aimLeadPitch * 1.20f) * flickWhipMult - pitchAccel * 0.0015f) * rotScale + noisePitchPerturb;

        const float flickRangeMult = 1.0f + (isOneHanded ? 0.50f : 0.26f) * phys.flickEnergy;
        const float maxYaw = 0.80f * flickRangeMult * (1.0f - (isStrictOptic ? 0.88f : 0.52f) * zoomBlend) * g_freeaim_wpn_max_angle * adsMult * ergoMaxAngle;
        const float maxPitch = 0.82f * flickRangeMult * (1.0f - (isStrictOptic ? 0.88f : 0.52f) * zoomBlend) * g_freeaim_wpn_max_angle * adsMult * ergoMaxAngle;

        Fvector wristTarget;
        wristTarget.x = targetYaw;
        wristTarget.y = targetPitch;
        wristTarget.z = 0.0f;
        ClampEllipticalXY(wristTarget.x, wristTarget.y, maxYaw, maxPitch);

        const float wbOmegaAccel = (13.6f + 6.8f * zoomBlend) * g_freeaim_wpn_speed * ergoSpeed;
        const float wbZetaAccel = (0.72f + 0.18f * zoomBlend) * g_freeaim_wpn_damping;
        const float wbOmegaOvershoot = (10.8f + 7.5f * zoomBlend) * g_freeaim_wpn_speed * ergoSpeed;
        const float wbZetaOvershoot = (0.43f + 0.36f * zoomBlend) * g_freeaim_wpn_damping;
        const float wbOmegaReturn = (15.8f + 6.8f * zoomBlend) * g_freeaim_wpn_speed * ergoSpeed;
        const float wbZetaReturn = (0.88f + 0.08f * zoomBlend) * g_freeaim_wpn_damping;
        const float wbOmegaReverse = (20.5f + 7.5f * zoomBlend + 3.5f * phys.reversalEnergy) * g_freeaim_wpn_speed * ergoSpeed;
        const float wbZetaReverse = (0.68f + 0.18f * zoomBlend) * g_freeaim_wpn_damping;

        phys.wristSpring.Update(wristTarget, simDt, phys.flickEnergy, wbOmegaAccel, wbZetaAccel, wbOmegaOvershoot, wbZetaOvershoot, wbOmegaReturn, wbZetaReturn, wbOmegaReverse,
                                wbZetaReverse);

        ClampEllipticalXY(phys.wristSpring.pos.x, phys.wristSpring.pos.y, maxYaw * 1.25f, maxPitch * 1.25f);
        phys.wristSpring.pos.z = 0.0f;

        const float opticLockScale = (isStrictOptic && IsZoomed()) ? 0.0f : (isStrictOptic ? std::max(0.0f, 1.0f - zoomBlend * 2.5f) : 1.0f);
        const float wYaw = phys.wristSpring.pos.x * opticLockScale;
        const float wPitch = phys.wristSpring.pos.y * opticLockScale;
        const float diagRollBias = -wYaw * wPitch * 0.24f;
        const float noiseRollPerturb = tremorNoiseRoll * 0.018f * (0.35f + kineticDisturb);
        const float wCant =
            std::clamp((wYaw * 0.16f + diagRollBias + phys.strafeVel * 0.012f * rotScale + noiseRollPerturb) * (1.0f - 0.72f * zoomBlend) * opticLockScale, -0.105f, 0.105f);

        g_bodycamBarrelWrist.wristRot.set(wYaw, wPitch, wCant);

        const float wAngleMag = _sqrt(wYaw * wYaw + wPitch * wPitch);
        const float wArc = 1.0f - _cos(wAngleMag);
        g_bodycamBarrelWrist.wristArcOffset.set(-_sin(wYaw) * 0.0072f, -_sin(wPitch) * 0.0062f - (wArc * 0.0065f), -wArc * 0.0125f);

        g_bodycamBarrelWrist.lateralEnergy = std::clamp(std::max(lateralSweepIntensity, phys.flickEnergy) * opticLockScale, 0.f, 1.f);
        g_bodycamBarrelWrist.zoomBlend = zoomBlend;
        g_bodycamBarrelWrist.valid = (opticLockScale > 0.001f);

        // 6. Translação do conjunto
        trans.c.mad(trans.i, phys.armSpring.pos.x + tremorNoiseX * 0.0007f * loadTremorMult);
        trans.c.mad(trans.j, phys.armSpring.pos.y + tremorNoiseY * 0.0007f * loadTremorMult);
        trans.c.mad(trans.k, phys.armSpring.pos.z);

        float pitch = angle_normalize_signed(curDir.getP()) * GetInertionFactor() * 0.45f;
        clamp(pitch, inertion_data.m_pitch_low_limit, PI);
        trans.c.mad(trans.k, -pitch * inertion_data.m_pitch_offset_d);
        trans.c.mad(trans.i, -pitch * inertion_data.m_pitch_offset_r);
        trans.c.mad(trans.j, -pitch * inertion_data.m_pitch_offset_n);
        return;
    }

    g_bodycamBarrelWrist.valid = false;

    // Original engine fallback when g_freeaim_enabled == 0
    Fmatrix xform = trans;
    Fvector& origin = trans.c;

    Fvector cur_dir = Device.vCameraDirection;
    cur_dir.normalize_safe();

    Fvector diff_dir;
    diff_dir.sub(cur_dir, inert_st_last_dir);

    Fvector last;
    last.normalize_safe(inert_st_last_dir);
    const float dot = last.dotproduct(cur_dir);
    if (dot < EPS)
    {
        Fvector v0;
        v0.crossproduct(inert_st_last_dir, cur_dir);
        inert_st_last_dir.crossproduct(cur_dir, v0);
        diff_dir.sub(cur_dir, inert_st_last_dir);
    }

    float _tendto_speed, _origin_offset;
    if (IsZoomed())
    {
        float factor = GetInertionFactor();
        _tendto_speed = inertion_data.m_tendto_speed_aim - (inertion_data.m_tendto_speed_aim - inertion_data.m_tendto_speed) * factor;
        _origin_offset = inertion_data.m_origin_offset_aim - (inertion_data.m_origin_offset_aim - inertion_data.m_origin_offset) * factor;
        if (g_freeaim_enabled)
            _origin_offset *= factor;
    }
    else
    {
        _tendto_speed = inertion_data.m_tendto_speed;
        _origin_offset = inertion_data.m_origin_offset;
    }

    const float power_factor = GetInertionPowerFactor();
    _tendto_speed *= power_factor;
    _origin_offset *= power_factor;

    inert_st_last_dir.mad(diff_dir, _tendto_speed * Device.fTimeDelta);
    origin.mad(diff_dir, -_origin_offset);

    float pitch = angle_normalize_signed(cur_dir.getP());
    pitch *= GetInertionFactor();

    origin.mad(xform.k, -pitch * inertion_data.m_pitch_offset_d);
    origin.mad(xform.i, -pitch * inertion_data.m_pitch_offset_r);

    clamp(pitch, inertion_data.m_pitch_low_limit, PI);
    origin.mad(xform.j, -pitch * inertion_data.m_pitch_offset_n);
}


// Обновление координат текущего худа
void CHudItem::UpdateHudAdditional(Fmatrix& trans, const bool need_update_collision)
{
    if (!need_update_collision)
        return;

    UpdateInertion(trans);

    Fvector summary_offset{}, summary_rotate{};

    attachable_hud_item* hi = HudItemData();
    u8 idx = GetCurrentHudOffsetIdx();
    const bool b_aiming = idx != hud_item_measures::m_hands_offset_type_normal && idx != hud_item_measures::m_hands_offset_type_lowered;
    Fvector zr_offs = hi->m_measures.m_hands_offset[hud_item_measures::m_hands_offset_pos][idx];
    Fvector zr_rot = hi->m_measures.m_hands_offset[hud_item_measures::m_hands_offset_rot][idx];

    //============= Поворот ствола во время аима =============//
    {
        const float factor = Device.fTimeDelta / m_fZoomRotateTime;

        // I AM DEAD - Dirty hack from delayed exit from aim
        if (IsZoomed())
            m_fZoomRotationFactor += factor * 2.f;
        else
            m_fZoomRotationFactor -= factor * 2.f;

        clamp(m_fZoomRotationFactor, 0.f, 1.f);

        if (!zr_offs.similar(current_difference[0], EPS))
            current_difference[0].lerp(current_difference[0], zr_offs, factor * 2.f);

        if (!zr_rot.similar(current_difference[1], EPS))
            current_difference[1].lerp(current_difference[1], zr_rot, factor * 2.f);

        summary_offset.add(current_difference[0]);
    }
    //====================================================//

    auto pActor = smart_cast<const CActor*>(object().H_Parent());
    const u32 iMovingState = pActor->MovingState();
    idx = b_aiming ? 1ui8 : 0ui8;

    //============= Боковой стрейф с оружием =============//
    {
        const bool bEnabled = m_strafe_offset[2][idx].x;
        if (bEnabled)
        {
            float fStrafeMaxTime = m_strafe_offset[2][idx].y; // Макс. время в секундах, за которое произойдет смещение худа при стрейфах

            if (fStrafeMaxTime <= EPS)
                fStrafeMaxTime = 0.01f;

            const float fStepPerUpd = Device.fTimeDelta / fStrafeMaxTime; // Величина изменение фактора смещения худа при стрейфах

            Fvector current_moving_offs{}, current_moving_rot{};

            if (iMovingState & mcLStrafe) // Двигаемся влево
            {
                current_moving_offs.set(-m_strafe_offset[0][idx]);
                current_moving_rot.set(-m_strafe_offset[1][idx]);
            }
            else if (iMovingState & mcRStrafe) // Двигаемся вправо
            {
                current_moving_offs.set(m_strafe_offset[0][idx]);
                current_moving_rot.set(m_strafe_offset[1][idx]);
            }
            else // Двигаемся в любом другом направлении
            {
                current_moving_offs.set(Fvector{});
                current_moving_rot.set(Fvector{});
            }

            current_moving_rot.mul(-PI / 180.f); //
            if (g_freeaim_enabled)
                current_moving_rot.mul(0.35f);

            if (!current_moving_offs.similar(current_strafe[0], EPS))
                current_strafe[0].lerp(current_strafe[0], current_moving_offs, fStepPerUpd);

            if (!current_moving_rot.similar(current_strafe[1], EPS))
                current_strafe[1].lerp(current_strafe[1], current_moving_rot, fStepPerUpd);

            summary_offset.add(current_strafe[0]);
            summary_rotate.add(current_strafe[1]);

            if (g_freeaim_enabled)
            {
                current_moving_offs.mul(0.20f);
                current_moving_rot.mul(0.20f);
            }
        }
    }

    //=============== Эффекты прыжка ===============//
    {
        const bool bEnabled = m_jump_offset[2][idx].x;
        if (bEnabled)
        {
            float fJumpMaxTime = m_jump_offset[2][idx].y; // Макс. время в секундах, за которое произойдет смещение худа при прыжке

            if (fJumpMaxTime <= EPS)
                fJumpMaxTime = 0.01f;

            const float fStepPerUpd = Device.fTimeDelta / fJumpMaxTime; // Величина изменение фактора смещения худа при прыжке

            Fvector current_jump_offs{}, current_jump_rot{};

            if (iMovingState & mcJump) // Прыжок
            {
                current_jump_offs.set(m_jump_offset[0][idx]);
                current_jump_rot.set(m_jump_offset[1][idx]);
            }
            else if (iMovingState & mcFall) // Полет
            {
                current_jump_offs.set(m_fall_offset[0][idx]);
                current_jump_rot.set(m_fall_offset[1][idx]);
            }
            else if (iMovingState & mcLanding || iMovingState & mcLanding2) // Полет
            {
                current_jump_offs.set(m_landing_offset[0][idx]);
                current_jump_rot.set(m_landing_offset[1][idx]);
            }
            else
            {
                current_jump_offs.set(Fvector{});
                current_jump_rot.set(Fvector{});
            }

            float koef = iMovingState & mcLanding2 ? 1.3 : 1.0;
            current_jump_offs.mul(koef);
            current_jump_rot.mul(koef);
            current_jump_rot.mul(-PI / 180.f); // Преобразуем углы в радианы

            if (!current_jump_offs.similar(current_jump[0], EPS))
                current_jump[0].lerp(current_jump[0], current_jump_offs, fStepPerUpd);

            if (!current_jump_rot.similar(current_jump[1], EPS))
                current_jump[1].lerp(current_jump[1], current_jump_rot, fStepPerUpd);

            summary_offset.add(current_jump[0]);
            summary_rotate.add(current_jump[1]);
        }
    }

    //=============== Эффекты наклонов ===================//
    {
        const bool bEnabled = m_lookout_offset[2][idx].x;
        if (bEnabled)
        {
            float fLookoutMaxTime = m_lookout_offset[2][idx].y; // Макс. время в секундах, за которое мы наклонимся из центрального положения
            if (fLookoutMaxTime <= EPS)
                fLookoutMaxTime = 0.01f;

            const float fStepPerUpd = Device.fTimeDelta / fLookoutMaxTime; // Величина изменение фактора поворота

            float koef{1.f};
            if ((iMovingState & mcCrouch) && (iMovingState & mcAccel))
                koef = 0.5; // во сколько раз менять амплитуду при полном присяде
            else if (iMovingState & mcCrouch)
                koef = 0.75; // во сколько раз менять амплитуду при присяде

            Fvector current_lookout_offs{}, current_lookout_rot{};

            if ((iMovingState & mcLLookout) && !(iMovingState & mcRLookout)) // Выглядываем влево
            {
                current_lookout_offs.set(-m_lookout_offset[0][idx]);
                current_lookout_rot.set(-m_lookout_offset[1][idx]);
            }
            else if ((iMovingState & mcRLookout) && !(iMovingState & mcLLookout)) // Выглядываем вправо
            {
                current_lookout_offs.set(m_lookout_offset[0][idx]);
                current_lookout_rot.set(m_lookout_offset[1][idx]);
            }
            else
            {
                current_lookout_offs.set(Fvector{});
                current_lookout_rot.set(Fvector{});
            }

            current_lookout_offs.mul(koef);
            current_lookout_rot.mul(koef);
            current_lookout_rot.mul(-PI / 180.f); // Преобразуем углы в радианы

            if (!current_lookout_offs.similar(current_lookout[0], EPS))
                current_lookout[0].lerp(current_lookout[0], current_lookout_offs, fStepPerUpd);

            if (!current_lookout_rot.similar(current_lookout[1], EPS))
                current_lookout[1].lerp(current_lookout[1], current_lookout_rot, fStepPerUpd);

            summary_offset.add(current_lookout[0]);
            summary_rotate.add(current_lookout[1]);
        }
    }

    //=============== Эффекты стойки ===================//
    {
        const bool bEnabled = m_move_offset[2].x;
        if (bEnabled)
        {
            float fMoveMaxTime = m_move_offset[2].y; // Макс. время в секундах, за которое мы наклонимся из центрального положения
            if (fMoveMaxTime <= EPS)
                fMoveMaxTime = 0.01f;

            const float fStepPerUpd = Device.fTimeDelta / fMoveMaxTime; // Величина изменение фактора поворота

            float koef{};
            if ((iMovingState & mcCrouch) && (iMovingState & mcAccel))
                koef = 1.0; // во сколько раз менять амплитуду при полном присяде
            else if (iMovingState & mcCrouch)
                koef = 0.5; // во сколько раз менять амплитуду при присяде

            Fvector current_move_offs{}, current_move_rot{};

            if (iMovingState & mcCrouch) // Выглядываем влево
            {
                current_move_offs.set(m_move_offset[0]);
                current_move_rot.set(m_move_offset[1]);
            }
            else
            {
                current_move_offs.set(Fvector{});
                current_move_rot.set(Fvector{});
            }

            auto pda = smart_cast<CPda*>(this);
            auto missile = smart_cast<CMissile*>(this);

            current_move_offs.mul(koef);
            current_move_rot.mul(koef);
            current_move_offs.mul(!IsZoomed());
            current_move_rot.mul(!IsZoomed());
            current_move_offs.mul(!pda && !missile);
            current_move_rot.mul(!pda && !missile);
            current_move_rot.mul(-PI / 180.f); // Преобразуем углы в радианы

            if (!current_move_offs.similar(current_move[0], EPS))
                current_move[0].lerp(current_move[0], current_move_offs, fStepPerUpd);

            if (!current_move_rot.similar(current_move[1], EPS))
                current_move[1].lerp(current_move[1], current_move_rot, fStepPerUpd);

            summary_offset.add(current_move[0]);
            summary_rotate.add(current_move[1]);
        }
    }

    //=============== Эффекты ходьбы ===================//
    {
        const bool bEnabled = m_walk_offset[2].x;
        if (bEnabled)
        {
            float fWalkMaxTime = m_walk_offset[2].y; // Макс. время в секундах, за которое мы наклонимся из центрального положения
            if (fWalkMaxTime <= EPS)
                fWalkMaxTime = 0.01f;

            const float fStepPerUpd = Device.fTimeDelta / fWalkMaxTime; // Величина изменение фактора поворота

            float koef{1.f};
            if ((iMovingState & mcCrouch) && (iMovingState & mcAccel))
                koef = 0.5; // во сколько раз менять амплитуду при полном присяде
            else if (iMovingState & mcCrouch)
                koef = 0.7; // во сколько раз менять амплитуду при присяде

            Fvector current_walk_offs{}, current_walk_rot{};

            if (iMovingState & mcFwd)
            {
                current_walk_offs.set(m_walk_offset[0]);
                current_walk_rot.set(m_walk_offset[1]);
            }
            else if (iMovingState & mcBack)
            {
                current_walk_offs.set(m_walk_offset[0].x, m_walk_offset[0].y, -m_walk_offset[0].z);
                current_walk_rot.set(m_walk_offset[1]);
            }
            else
            {
                current_walk_offs.set(Fvector{});
                current_walk_rot.set(Fvector{});
            }

            auto pda = smart_cast<CPda*>(this);
            auto missile = smart_cast<CMissile*>(this);

            current_walk_offs.mul(koef);
            current_walk_rot.mul(koef);
            current_walk_offs.mul(!IsZoomed());
            current_walk_rot.mul(!IsZoomed());
            current_walk_offs.mul(!pda && !missile);
            current_walk_rot.mul(!pda && !missile);
            current_walk_rot.mul(-PI / 180.f); // Преобразуем углы в радианы

            if (!current_walk_offs.similar(current_walk[0], EPS))
                current_walk[0].lerp(current_walk[0], current_walk_offs, fStepPerUpd);

            if (!current_walk_rot.similar(current_walk[1], EPS))
                current_walk[1].lerp(current_walk[1], current_walk_rot, fStepPerUpd);

            summary_offset.add(current_walk[0]);
            summary_rotate.add(current_walk[1]);
        }
    }

    //================ Применение эффектов ===============//
    {
        // поворот с сохранением смещения by Zander
        Fvector _angle{}, _pos{trans.c};
        trans.getHPB(_angle);
        _angle.add(-summary_rotate);

        // Msg("##[%s] summary_rotate: [%f,%f,%f]", __FUNCTION__, summary_rotate.x, summary_rotate.y, summary_rotate.z);
        trans.setHPB(_angle.x, _angle.y, _angle.z);
        trans.c = _pos;

        Fmatrix hud_rotation;
        hud_rotation.identity();

        //================ Прицеливание ===============//
        hud_rotation.rotateX(current_difference[1].x);

        Fmatrix hud_rotation_part;
        hud_rotation_part.identity();
        hud_rotation_part.rotateY(current_difference[1].y);
        hud_rotation.mulA_43(hud_rotation_part);

        hud_rotation_part.identity();
        hud_rotation_part.rotateZ(current_difference[1].z);
        hud_rotation.mulA_43(hud_rotation_part);

        // Msg("--[%s] summary_offset: [%f,%f,%f]", __FUNCTION__, summary_offset.x, summary_offset.y, summary_offset.z);

        hud_rotation.translate_over(summary_offset);
        trans.mulB_43(hud_rotation);
    }
    //====================================================//

    UpdateCollision(trans);
}

float CHudItem::GetHudFov()
{
    // Рассчитываем HUD FOV от бедра (с учётом упирания в стены)
    if (m_nearwall_on)
    {
        // Получаем расстояние от камеры до точки в прицеле
        float dist = CollisionAllowed() ? saved_rq_range : HUD().GetCurrentRayQuery().range;

        // Интерполируем расстояние в диапазон от 0 (min) до 1 (max)
        clamp(dist, m_nearwall_dist_min, m_nearwall_dist_max);
        const float fDistanceMod = ((dist - m_nearwall_dist_min) / (m_nearwall_dist_max - m_nearwall_dist_min)); // 0.f ... 1.f

        // Плавно высчитываем итоговый FOV от бедра
        float src = m_nearwall_speed_mod * Device.fTimeDelta;
        clamp(src, 0.f, 1.f);

        const float fTrgFov = (IsZoomed() ? m_nearwall_target_aim_hud_fov : m_nearwall_target_hud_fov) +
            fDistanceMod * ((m_base_fov > 0.0f ? m_base_fov : psHUD_FOV_def) - (IsZoomed() ? m_nearwall_target_aim_hud_fov : m_nearwall_target_hud_fov));
        m_nearwall_last_hud_fov = m_nearwall_last_hud_fov * (1 - src) + fTrgFov * src;
    }

    return m_nearwall_last_hud_fov;
}

constexpr const char* BOBBING_SECT = "wpn_bobbing_effector";
constexpr float SPEED_REMINDER = 5.f;
CHudItem::CWeaponBobbing::CWeaponBobbing(CHudItem* parent) : parent_hud_item(parent)
{
    fTime = 0.f;
    fReminderFactor = 0.f;
    is_limping = false;

    m_fAmplitudeController = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "controller_amplitude", 0.003f);
    m_fAmplitudeRun = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "run_amplitude", 0.0075f);
    m_fAmplitudeWalk = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "walk_amplitude", 0.005f);
    m_fAmplitudeLimp = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "limp_amplitude", 0.011f);

    m_fSpeedRun = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "run_speed", 6.74f);
    m_fSpeedWalk = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "walk_speed", 6.26f);
    m_fSpeedLimp = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "limp_speed", 4.6f);

    m_fCrouchFactor = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "crouch_k", 0.75f);
    m_fZoomFactor = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "zoom_k", 1.f);
    m_fScopeZoomFactor = READ_IF_EXISTS(pSettings, r_float, BOBBING_SECT, "scope_zoom_k", m_fZoomFactor);
}

void CHudItem::CWeaponBobbing::CheckState()
{
    dwMState = Actor()->get_state();
    is_limping = Actor()->conditions().IsLimping();
    m_bZoomMode = Actor()->IsZoomAimingMode();
    fTime += Device.fTimeDelta;
}

void CHudItem::CWeaponBobbing::Update(Fmatrix& m, Fmatrix& m2)
{
    CheckState();

    // mmccxvii: Тряска рук при воздействии контролера
    const bool ControllerCondition = Actor()->PsyAuraAffect;

    if ((dwMState & ACTOR_DEFS::mcAnyMove) || ControllerCondition)

    {
        if (fReminderFactor < 1.f)
            fReminderFactor += SPEED_REMINDER * Device.fTimeDelta;
        else
            fReminderFactor = 1.f;
    }
    else
    {
        if (fReminderFactor > 0.f)
            fReminderFactor -= SPEED_REMINDER * Device.fTimeDelta;
        else
            fReminderFactor = 0.f;
    }

    if (!fsimilar(fReminderFactor, 0))
    {
        float k = (dwMState & ACTOR_DEFS::mcCrouch) ? m_fCrouchFactor : 1.f;
        float k2 = k;

        if (m_bZoomMode)
        {
            float zoom_factor = m_fZoomFactor;

            auto wpn = smart_cast<CWeapon*>(parent_hud_item);
            if (wpn && wpn->IsScopeAttached() && !wpn->IsGrenadeMode())
                zoom_factor = m_fScopeZoomFactor;

            k2 *= zoom_factor;
        }

        float A, ST;

        // mmccxvii: Тряска рук при воздействии контролера
        if (ControllerCondition)
        {
            A = m_fAmplitudeController * k;
            ST = m_fSpeedRun * 10 * fTime * k;
        }
        else if (isActorAccelerated(dwMState, m_bZoomMode))
        {
            A = m_fAmplitudeRun * k2;
            ST = m_fSpeedRun * fTime * k;
        }
        else if (is_limping)
        {
            A = m_fAmplitudeLimp * k2;
            ST = m_fSpeedLimp * fTime * k;
        }
        else
        {
            A = m_fAmplitudeWalk * k2;
            ST = m_fSpeedWalk * fTime * k;
        }

        if (g_freeaim_enabled && !ControllerCondition)
            A *= 0.25f;

        float _sinA = _abs(_sin(ST) * A) * fReminderFactor;

        // mmccxvii: Тряска рук при воздействии контролера
        if (ControllerCondition)
            _sinA *= ::Random.randF(-1.0f, 1.0f);

        float _cosA = _cos(ST) * A * fReminderFactor;

        // применяем к матрице положения рук

        Fvector dangle;
        Fmatrix R, mR;

        dangle.x = _cosA;
        dangle.z = _cosA;
        dangle.y = _sinA;

        R.setHPB(dangle.x, dangle.y, dangle.z);

        m.c.y += _sinA;

        mR.mul(m, R);

        m.k.set(mR.k);
        m.j.set(mR.j);

        m2.c.y += _sinA;

        mR.mul(m2, R);

        m2.k.set(mR.k);
        m2.j.set(mR.j);
    }
}

void CHudItem::GetBoneOffsetPosDir(const shared_str& bone_name, Fvector& dest_pos, Fvector& dest_dir, const Fvector& offset)
{
    const u16 bone_id = HudItemData()->m_model->LL_BoneID(bone_name);
    ASSERT_FMT(bone_id != BI_NONE, "!![%s] bone [%s] not found in weapon [%s]", __FUNCTION__, bone_name.c_str(), world_sect.c_str());
    Fmatrix& fire_mat = HudItemData()->m_model->LL_GetTransform(bone_id);
    fire_mat.transform_tiny(dest_pos, offset);
    HudItemData()->m_item_transform.transform_tiny(dest_pos);
    dest_pos.add(Device.vCameraPosition);
    dest_dir.set(0.f, 0.f, 1.f);
    HudItemData()->m_item_transform.transform_dir(dest_dir);
}

extern ENGINE_API float psHUD_FOV;

void CHudItem::CorrectDirFromWorldToHud(Fvector& worldPos)
{
    Fmatrix hud_project;
    hud_project.build_projection(deg2rad(psHUD_FOV <= 1.f ? psHUD_FOV * Device.fFOV : psHUD_FOV), Device.fASPECT, HUD_VIEWPORT_NEAR,
                                 g_pGamePersistent->Environment().CurrentEnv->far_plane);

    Device.mView.transform_dir(worldPos);
    hud_project.transform_dir(worldPos);

    Fmatrix{Device.mProject}.invert().transform_dir(worldPos);
    Fmatrix{Device.mView}.invert().transform_dir(worldPos);
}

void CHudItem::TimeLockAnimation()
{
    const u32 state = GetState();
    if ((state == eDeviceSwitch || state == eReload) && GetHUDmode())
    {
        string128 anm_time_param;
        xr_strconcat(anm_time_param, "lock_time_end_", m_current_motion.c_str());
        const float time = READ_IF_EXISTS(pSettings, r_float, HudSection(), anm_time_param, 0) * 1000.f; // Читаем с конфига время анимации (например, lock_time_end_anm_reload)
        const float current_time = Device.dwTimeGlobal - m_dwMotionStartTm;
        if (time && current_time >= time)
        {
            if (state == eDeviceSwitch)
            {
                DeviceUpdate();
            }
            else if (state == eReload)
            {
                if (auto wpn = smart_cast<CWeapon*>(this))
                    wpn->update_visual_bullet_textures();
            }
        }
    }
}

void CHudItem::OnAnimationEnd(u32 state)
{
    switch (state)
    {
    case eSprintStart:
        SprintType = true;
        SwitchState(eIdle);
        break;
    case eSprintEnd:
        SprintType = false;
        SwitchState(eIdle);
        break;
    case eBore:
        SetPending(FALSE);
        SwitchState(eIdle);
        break;
    }
}

bool CHudItem::AnmIdleMovingAllowed() const { return !HudBobbingAllowed() || Actor()->PsyAuraAffect; }
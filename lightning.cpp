// lightning.cpp
#include "../headers/includes.h"

#include <unordered_map>
#include <vector>
#include <cmath>
#include <cstdint>
#include <algorithm>

// !!! lightning_axis_t объяви в .h (или уже объявлен), например:
// enum class lightning_axis_t : uint8_t { vertical, horizontal };

struct lightning_bolt_t {
    c_vec2 start, end;
    float timer = 0.f;
    float duration = 1.f;
    std::vector<c_vec2> segments;
    ImColor color{};
    float intensity = 1.f;
    float thickness = 0.25f;
    float progress = 0.f;
};

namespace
{
    constexpr float  LIGHTNING_INTERVAL = 0.7f;
    constexpr double LIGHTNING_SYSTEM_TTL = 3.0; // сек — через сколько удалять систему, если её больше не вызывают
    constexpr float  AREA_EPS = 0.01f;

    static inline void normalize_area(const c_vec2& a, const c_vec2& b, c_vec2& out_min, c_vec2& out_max)
    {
        out_min = c_vec2{ std::min(a.x, b.x), std::min(a.y, b.y) };
        out_max = c_vec2{ std::max(a.x, b.x), std::max(a.y, b.y) };
    }

    static inline float frand01()
    {
        return (rand() % 10000) * 0.0001f; // 0..1
    }

    static inline float frand(float a, float b)
    {
        return a + (b - a) * frand01();
    }

    static inline bool feq(float a, float b, float eps = AREA_EPS)
    {
        return std::fabs(a - b) <= eps;
    }

    struct lightning_system_t
    {
        std::vector<lightning_bolt_t> bolts;
        float spawn_timer = 0.f;

        float last_dpi = 0.f;
        c_vec2 last_area_min{};
        c_vec2 last_area_max{};
        lightning_axis_t last_axis = lightning_axis_t::vertical;
        bool has_state = false;

        int last_update_frame = -1;  // защита от нескольких апдейтов в одном кадре
        double last_seen_time = 0.0; // для очистки неиспользуемых систем
    };

    struct lightning_key_t
    {
        int x1, y1, x2, y2;
        uint8_t axis;

        bool operator==(const lightning_key_t& o) const noexcept
        {
            return x1 == o.x1 && y1 == o.y1 && x2 == o.x2 && y2 == o.y2 && axis == o.axis;
        }
    };

    struct lightning_key_hash_t
    {
        size_t operator()(const lightning_key_t& k) const noexcept
        {
            // FNV-1a 64-bit
            uint64_t h = 1469598103934665603ULL;
            auto mix = [&h](uint64_t v)
                {
                    h ^= v;
                    h *= 1099511628211ULL;
                };
            mix((uint32_t)k.x1);
            mix((uint32_t)k.y1);
            mix((uint32_t)k.x2);
            mix((uint32_t)k.y2);
            mix((uint32_t)k.axis);
            return (size_t)h;
        }
    };

    static std::unordered_map<lightning_key_t, lightning_system_t, lightning_key_hash_t> g_systems;
    static int g_last_prune_frame = -1;

    static lightning_key_t make_key(const c_vec2& area_min, const c_vec2& area_max, lightning_axis_t axis)
    {
        auto r = [](float v) -> int { return (int)std::lround(v); };
        return lightning_key_t{ r(area_min.x), r(area_min.y), r(area_max.x), r(area_max.y), (uint8_t)axis };
    }

    static void prune_systems(double now)
    {
        for (auto it = g_systems.begin(); it != g_systems.end(); )
        {
            if (now - it->second.last_seen_time > LIGHTNING_SYSTEM_TTL)
                it = g_systems.erase(it);
            else
                ++it;
        }
    }

    // -------------------------------------------------------------------------
    // Generation
    // -------------------------------------------------------------------------

    static void generate_lightning_bolt(lightning_system_t& sys, const c_vec2& area_min, const c_vec2& area_max, lightning_axis_t axis)
    {
        const float area_width = area_max.x - area_min.x;
        const float area_height = area_max.y - area_min.y;

        if (area_width < 1.0f || area_height < 1.0f)
            return;

        lightning_bolt_t bolt{};

        if (axis == lightning_axis_t::vertical)
        {
            const float x = area_min.x + frand01() * area_width;
            const bool reverse = (rand() & 1) != 0;

            bolt.start = c_vec2{ x, reverse ? area_max.y : area_min.y };
            bolt.end = c_vec2{ x + frand(-10.f, 10.f), reverse ? area_min.y : area_max.y };

            bolt.end.x = ImClamp(bolt.end.x, area_min.x, area_max.x);
            bolt.end.y = ImClamp(bolt.end.y, area_min.y, area_max.y);
        }
        else // horizontal
        {
            const float y = area_min.y + frand01() * area_height;
            const bool reverse = (rand() & 1) != 0;

            bolt.start = c_vec2{ reverse ? area_max.x : area_min.x, y };
            bolt.end = c_vec2{ reverse ? area_min.x : area_max.x, y + frand(-10.f, 10.f) };

            bolt.end.x = ImClamp(bolt.end.x, area_min.x, area_max.x);
            bolt.end.y = ImClamp(bolt.end.y, area_min.y, area_max.y);
        }

        bolt.timer = 0.f;
        bolt.duration = 1.f;
        bolt.intensity = 0.8f + (rand() % 40) * 0.005f;
        bolt.thickness = 0.25f;
        bolt.progress = 0.0f;

        bolt.color = clr->accent;

        // midpoint displacement
        std::vector<c_vec2> points;
        points.push_back(bolt.start);
        points.push_back(bolt.end);

        int   iterations = 2 + rand() % 2;
        float displacement = 8.0f;

        for (int iter = 0; iter < iterations; iter++)
        {
            std::vector<c_vec2> new_points;
            new_points.reserve(points.size() * 2);

            for (size_t i = 0; i + 1 < points.size(); i++)
            {
                c_vec2 mid;
                mid.x = (points[i].x + points[i + 1].x) * 0.5f;
                mid.y = (points[i].y + points[i + 1].y) * 0.5f;

                c_vec2 dir = points[i + 1] - points[i];
                c_vec2 perp = c_vec2{ -dir.y, dir.x };
                float len = std::sqrt(perp.x * perp.x + perp.y * perp.y);
                if (len > 0.0f) { perp.x /= len; perp.y /= len; }

                float displace_amount = (frand01() - 0.5f) * displacement;
                mid = mid + perp * displace_amount;

                new_points.push_back(points[i]);
                new_points.push_back(mid);
            }

            new_points.push_back(points.back());
            points = std::move(new_points);

            displacement *= 0.4f;
        }

        bolt.segments = std::move(points);
        sys.bolts.push_back(std::move(bolt));
    }

    static void generate_lightning_storm(lightning_system_t& sys, const c_vec2& area_min, const c_vec2& area_max, lightning_axis_t axis,
        int min_bolts = 3, int max_bolts = 8)
    {
        if (max_bolts < min_bolts)
            std::swap(min_bolts, max_bolts);

        int bolt_count = min_bolts + rand() % (max_bolts - min_bolts + 1);
        for (int i = 0; i < bolt_count; i++)
            generate_lightning_bolt(sys, area_min, area_max, axis);
    }

    // -------------------------------------------------------------------------
    // Drawing
    // -------------------------------------------------------------------------

    static void draw_lightning_bolt(ImDrawList* draw_list, const lightning_bolt_t& bolt, float alpha = 1.0f)
    {
        size_t segments_to_draw = (size_t)(bolt.segments.size() * bolt.progress);
        if (segments_to_draw < 2) segments_to_draw = 2;
        if (segments_to_draw > bolt.segments.size()) segments_to_draw = bolt.segments.size();

        const float base_thickness = bolt.thickness * var->gui.dpi;

        ImColor main_color = bolt.color;
        main_color.Value.w *= alpha * bolt.intensity;

        ImColor glow_color = clr->layout;
        glow_color.Value.w *= alpha * (0.8f * bolt.intensity);

        ImColor core_color = clr->white;
        core_color.Value.w *= alpha * bolt.intensity;

        // glow
        for (size_t i = 0; i + 1 < segments_to_draw; i++)
            draw->line(draw_list, bolt.segments[i], bolt.segments[i + 1], glow_color, base_thickness * 4.0f);

        // main
        for (size_t i = 0; i + 1 < segments_to_draw; i++)
            draw->line(draw_list, bolt.segments[i], bolt.segments[i + 1], main_color, base_thickness * 2.0f);

        // core
        for (size_t i = 0; i + 1 < segments_to_draw; i++)
            draw->line(draw_list, bolt.segments[i], bolt.segments[i + 1], core_color, base_thickness);

        // micro-branches
        if (bolt.progress > 0.6f)
        {
            for (size_t i = 1; i + 1 < bolt.segments.size(); i++)
            {
                if (rand() % 100 < 25)
                {
                    c_vec2 branch_start = bolt.segments[i];
                    c_vec2 branch_end;

                    float branch_angle = (rand() % 180 - 90) * 3.14159f / 180.0f;
                    float branch_length = 3.0f + (rand() % 8);

                    c_vec2 dir = bolt.segments[i + 1] - bolt.segments[i];
                    float main_angle = std::atan2(dir.y, dir.x);

                    branch_end.x = branch_start.x + std::cos(main_angle + branch_angle) * branch_length;
                    branch_end.y = branch_start.y + std::sin(main_angle + branch_angle) * branch_length;

                    draw->line(draw_list, branch_start, branch_end, core_color, base_thickness * 0.5f);
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // Simulation
    // -------------------------------------------------------------------------

    static void update_lightning_system(lightning_system_t& sys, const c_vec2& area_min, const c_vec2& area_max, lightning_axis_t axis)
    {
        const int frame = GetFrameCount();
        if (sys.last_update_frame == frame)
            return; // этот system уже обновлялся в текущем кадре

        sys.last_update_frame = frame;

        const float dt = GetIO().DeltaTime;

        const bool state_changed =
            !sys.has_state ||
            sys.last_dpi != var->gui.dpi ||
            sys.last_axis != axis ||
            !feq(sys.last_area_min.x, area_min.x) ||
            !feq(sys.last_area_min.y, area_min.y) ||
            !feq(sys.last_area_max.x, area_max.x) ||
            !feq(sys.last_area_max.y, area_max.y);

        if (state_changed)
        {
            sys.bolts.clear();
            sys.spawn_timer = 0.f;

            sys.last_dpi = var->gui.dpi;
            sys.last_axis = axis;
            sys.last_area_min = area_min;
            sys.last_area_max = area_max;
            sys.has_state = true;
        }

        sys.spawn_timer += dt;

        if (sys.spawn_timer >= LIGHTNING_INTERVAL)
        {
            sys.spawn_timer = 0.f;

            if (rand() % 100 < 80)
            {
                generate_lightning_storm(sys, area_min, area_max, axis, 8, 15);
            }
            else
            {
                int single_bolts = 3 + rand() % 4;
                for (int i = 0; i < single_bolts; ++i)
                    generate_lightning_bolt(sys, area_min, area_max, axis);
            }
        }

        for (int i = (int)sys.bolts.size() - 1; i >= 0; --i)
        {
            auto& bolt = sys.bolts[i];

            bolt.timer += dt;
            bolt.progress += dt / bolt.duration;
            if (bolt.progress > 1.0f) bolt.progress = 1.0f;

            const float life = bolt.timer / bolt.duration;

            if (life > 0.6f)
                bolt.intensity *= 0.7f + (rand() % 100) * 0.006f;

            if (bolt.timer >= bolt.duration)
                sys.bolts.erase(sys.bolts.begin() + i);
        }
    }
} // namespace

// -----------------------------------------------------------------------------
// API
// -----------------------------------------------------------------------------

void c_widgets::update_lightnings(c_vec2 area_a, c_vec2 area_b, lightning_axis_t axis)
{
    c_vec2 area_min, area_max;
    normalize_area(area_a, area_b, area_min, area_max);

    const float w = area_max.x - area_min.x;
    const float h = area_max.y - area_min.y;
    if (w < 1.0f || h < 1.0f)
        return;

    const int frame = GetFrameCount();
    const double now = GetTime(); // глобальное время ImGui :contentReference[oaicite:1]{index=1}

    // чистим старые системы 1 раз за кадр
    if (g_last_prune_frame != frame)
    {
        prune_systems(now);
        g_last_prune_frame = frame;
    }

    const lightning_key_t key = make_key(area_min, area_max, axis);
    auto& sys = g_systems[key];
    sys.last_seen_time = now;

    update_lightning_system(sys, area_min, area_max, axis);

    if (sys.bolts.empty())
        return;

    ImDrawList* dl = gui->background_drawlist();

    draw->push_clip_rect(dl, area_min, area_max);
    for (const auto& bolt : sys.bolts)
        draw_lightning_bolt(dl, bolt, 1.0f);
    draw->pop_clip_rect(dl);
}

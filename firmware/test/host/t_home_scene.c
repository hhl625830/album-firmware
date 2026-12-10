/**
 * t_home_scene.c — 开机首屏三态判据的 host 断言
 *
 * 三态是产品的第一原则（用户只做传照片/找照片/选照片）：
 *   - 未绑定：首屏直接是二维码，不要求用户先摸 SET；
 *   - 已绑定在线：照片（由 photo_restore_last 接管，这里只保证不返回码页）；
 *   - 已绑定离线：照片 + 断网角标，同样不许出码。
 *
 * 判据必须与 app_main 首屏、ui_model 的 EV_UI_SHOW_QR 共用同一份实现
 * （app_state_home_scene），否则「开机看到的码」与「按 SET 看到的码」会漂移。
 */
#include "t.h"

#include "app_state.h"

int main(void)
{
    t_begin("开机首屏三态");

    /* ---- 真值表：paired × qr_available 的四种组合，结果唯一且确定 ---- */
    t_eq_int(app_state_home_scene(false, true), SCENE_BIND_QR,
             "未绑定 + 载荷可用 → 二维码页");
    t_eq_int(app_state_home_scene(false, false), SCENE_NET_CONFIG,
             "未绑定 + SN 取不到 → 大字配网引导（不编造码）");
    t_eq_int(app_state_home_scene(true, true), SCENE_IDLE,
             "已绑定 + 载荷残留 → IDLE（绝不回二维码页）");
    t_eq_int(app_state_home_scene(true, false), SCENE_IDLE,
             "已绑定 + 载荷空 → IDLE（拒绝配网引导）");

    /* ---- 硬约束：任何绑定态组合都推不出二维码页 ----
     * 这条不是真值表的重复：它锁的是「已绑定绝不显示码」的产品语义。
     * 将来若有人给函数加参数、改分支，真值表可能跟着改而漏改意图，
     * 这里用一句独立的断言把意图钉死。 */
    t_true(app_state_home_scene(true, true) != SCENE_BIND_QR,
           "已绑定 + 码可用 也绝不出二维码");
    t_true(app_state_home_scene(true, false) != SCENE_BIND_QR,
           "已绑定 + 码为空 也绝不出二维码");
    t_true(app_state_home_scene(true, true) != SCENE_NET_CONFIG,
           "已绑定 也不回配网引导页（那是给未绑定看的）");

    /* ---- 未绑定侧：码可用必须优先于大字提示 ----
     * 用户不必先摸 SET，扫码是唯一路径；退回大字只在 SN 真的取不到时发生。 */
    t_true(app_state_home_scene(false, true) != SCENE_NET_CONFIG,
           "未绑定 + 有码 不退化成大字提示");
    t_eq_int(app_state_home_scene(false, true), SCENE_BIND_QR,
             "未绑定开机首屏 = 二维码");

    /* ---- 确定性：同一输入永远同一输出（渲染循环每帧都可能调） ---- */
    for (int i = 0; i < 100; i++) {
        t_eq_int(app_state_home_scene(i % 2 == 0, i % 3 == 0),
                 app_state_home_scene(i % 2 == 0, i % 3 == 0),
                 "同一输入结果恒定");
    }

    return t_summary();
}

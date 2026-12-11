/*
 * web_server —— HTTP 服务实现
 *
 * 页面状态机：
 *
 *   PAGE_PROVISION ──提交凭据──> PAGE_CONNECTING ──连接成功──> PAGE_SUCCESS
 *        ▲                              │                            │
 *        │                              └──连接失败/断开─────────────┘
 *        │                                                           │ 3 秒后
 *        └──────────────── 掉线 <────────────────────────────── PAGE_DASHBOARD
 *
 * 同一个 httpd 承载全部页面，GET / 按当前状态返回对应内容。
 *
 * 其他约定：
 *   - 主面板的所有实时数据都取自 zone_ctrl，本组件只读不存；整机共用一个目标温度，不是每路一个
 *   - 除配网页和主面板外，还兼做 captive portal：用通配路由把手机的联网探测请求 302 到热点地址
 *     （这条路由同时负责把未注册的探测路径统一导向配网页）
 *   - 路由条数受 httpd_config_t.max_uri_handlers 限制，加路由时必须同步调大，否则注册失败
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_partition.h"
#include "esp_system.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "wifi_prov.h"
#include "device_id.h"
#include "web_server.h"
#include "web_auth.h"
#include "aliyun_mqtt.h"
#include "aliyun_thing.h"
#include "factory_reset.h"
#include "llm.h"
#include "agent.h"
#include "taskmgr.h"
#include "cJSON.h"
#include "scheduler.h"
#include "sht4x.h"
#include "zone_ctrl.h"

#define TAG "web_server"

/* 温室路数，必须与 zone_ctrl 的 ZONE_CTRL_COUNT 一致，否则按需改这里 */
#define ZONE_COUNT        6
/* 表单只有 ssid 和 password 两个字段，512 字节足够；超长请求体直接判非法 */
#define HTTP_MAX_REQ_LEN  512
#define SUCCESS_HOLD_MS   3000      /* 成功页停留 3 秒后进入主面板 */

typedef enum {
    PAGE_PROVISION = 0,   /* 配网页：列出附近热点，点选后填密码 */
    PAGE_CONNECTING,      /* 正在连接 */
    PAGE_SUCCESS,         /* 连接成功，停留 3 秒 */
    PAGE_DASHBOARD,       /* 数据查看 + 温区配置 */
} page_state_t;

/* 温度与目标温度的唯一真源是 zone_ctrl，这里不缓存，只做展示。 */

static httpd_handle_t s_httpd;
/* s_page 由 httpd 任务和 WiFi 事件回调任务共同读写，但只做整型赋值，不需要加锁 */
static page_state_t s_page = PAGE_PROVISION;
static int64_t s_success_at;          /* 进入成功页的时刻 */

/* ------------------------------------------------------------------ */
/* 工具                                                                */
/* ------------------------------------------------------------------ */

/**
 * 把字符串安全地放进 JSON：转义引号与反斜杠，控制字符转成 \uXXXX。
 *
 * 边界必须按「每个分支实际要写几个字节」来算，不能统一按 2 字节：
 * 控制字符展开成 \uXXXX 是 6 个字节，而 snprintf 截断时返回的是
 * 「本应写入的长度」而不是实际写入的长度 —— 把它直接加到 o 上，
 * o 就会算出超出缓冲的下标，最后那一句 dst[o] = '\0' 就是越界写。
 * 恶意 SSID 只要带上几个控制字符就能触发。
 *
 * @param dst      输出缓冲
 * @param dst_size 输出缓冲长度
 * @param src      输入串
 */
static void json_escape(char *dst, size_t dst_size, const char *src)
{
    size_t o = 0;

    for (size_t i = 0; src[i] != '\0'; i++) {
        if (src[i] == '"' || src[i] == '\\') {
            if (o + 2 > dst_size) {
                break;
            }
            dst[o++] = '\\';
            dst[o++] = src[i];
        } else if ((unsigned char)src[i] < 0x20) {
            /* \uXXXX 是 6 个字节，末尾还要留一个 '\0' */
            if (o + 7 > dst_size) {
                break;
            }
            int n = snprintf(dst + o, dst_size - o, "\\u%04x", src[i]);
            if (n < 0 || (size_t)n >= dst_size - o) {
                break;
            }
            o += (size_t)n;
        } else {
            if (o + 2 > dst_size) {
                break;
            }
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

/**
 * 取当前应该渲染哪个页面。
 *
 * 顺带完成状态推进：成功页停留够 SUCCESS_HOLD_MS 后自动切到主面板，
 * 靠的是这里被调用时顺手改状态，省掉一个定时器。
 */
static page_state_t current_page(void)
{
    if (s_page == PAGE_SUCCESS) {
        if (esp_timer_get_time() - s_success_at >= SUCCESS_HOLD_MS) {
            s_page = PAGE_DASHBOARD;
        }
    }
    return s_page;
}

/**
 * 把页面状态翻译成 /api/status 里给前端看的英文短名。
 */
static const char *page_state_name(void)
{
    switch (current_page()) {
    case PAGE_PROVISION:  return "provision";
    case PAGE_CONNECTING: return "connecting";
    case PAGE_SUCCESS:    return "success";
    case PAGE_DASHBOARD:  return "dashboard";
    default:              return "unknown";
    }
}

/* ------------------------------------------------------------------ */
/* 页面样式与脚本（各页面共用）                                          */
/* ------------------------------------------------------------------ */

/* 各页面共用的前端小工具：统一发 POST、统一处理 401、统一转义。
   放在宏里是因为六个页面各写一遍太啰嗦，改一处漏一处更难查。

   api() 遇到 401 会跳登录页，并返回一个永不结束的 Promise ——
   页面正在跳转，后面的回调不执行，也不会弹出「请求失败」之类的报错。 */
#define JS_HELPERS \
    "function post(u,o){return api(u,{method:'POST'," \
    "headers:{'Content-Type':'application/x-www-form-urlencoded'}," \
    "body:new URLSearchParams(o)});}" \
    "function api(u,o){return fetch(u,o).then(function(r){" \
    "if(r.status===401){location.href='/login';" \
    "return new Promise(function(){});}" \
    "return r.json();});}" \
    "function esc(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;')" \
    ".replace(/>/g,'&gt;').replace(/\"/g,'&quot;').replace(/'/g,'&#39;');}"

/* 密码框右侧的「显示 / 隐藏」按钮 —— 登录页、改密码页、配网页共用。
   密码输入框默认是密文，长密码和特殊字符没法核对，
   加个眼睛按钮（这里是文字按钮，省掉 SVG 的引号转义）。 */
#define JS_PWD \
    "function togglePwd(id,btn){var i=document.getElementById(id);" \
    "var s=(i.type==='password');i.type=s?'text':'password';" \
    "btn.textContent=s?'隐藏':'显示';}"

/* ------------------------------------------------------------------ */
/* Apple 风格设计系统（试点：登录页 / 仪表盘 / 设置页）                 */
/* ------------------------------------------------------------------ */

/*
 * 设计依据是仓库根目录的 DESIGN-apple.md（苹果官网的设计语言分析）。
 *
 * 落地时做了三处取舍，说明一下免得后面看不懂：
 *
 * 1. 只做浅色。设计稿里的明暗交替 tile 是营销站手法，设备控制台要做成
 *    跟随系统的暗色，等于多一整套配色变量；这里按开发者要求先固定浅色。
 *
 * 2. 状态色保留（加热橙 / 达标绿 / 异常红）。规范说「不要第二个品牌色」，
 *    指的是交互强调色；温控状态是语义色，而且都带文字，不靠颜色单独传达。
 *    但全部改成平涂 —— 原来的渐变药丸 + 投影是 iOS 风，与规范冲突。
 *
 * 3. 阴影只留给产品图。规范里整个系统只有一处阴影，且只给照片。
 *    所以卡片一律用 1px 发丝边框（#e0e0e0）代替阴影。
 *
 * 类名一律 a- 前缀：各页面共用的 .warn / .sec / .card / .pill 这些通用类名
 * 会被别的页面的样式盖掉（README「关键约束」里记过这个坑），
 * 所以新样式不碰任何裸类名。
 *
 * 后来的补正（2026-11）：版式与视觉语言一个字没动，只把「看不见但更正确」
 * 的地方补齐了 —— 颜色全部收进 :root、焦点环补全、动效可降级、
 * 小字对比度抬到 4.5:1、装饰性 SVG 标 aria-hidden、禁用态给三个信号。
 * 详细清单见 README「界面风格」那一节。
 *
 * 宏的第一行是 Hallmark 戳：记着这套设计由哪份规范约束、哪些门禁被豁免
 * （7b 的纯黑白表面、29 的磨砂 sub-nav）。改样式前先读它。
 */
#define CSS_APPLE \
    "/* Hallmark · pre-emit critique: P4 H4 E4 S4 R5 V3 · weakest: S, the panel reads like any " \
    "device console; the locked DESIGN-apple.md system supplies the voice and the greenhouse " \
    "readouts supply the specificity · surface: absolute · redesign: polish · shape: app screen " \
    "· posture: restrained · nav: black global bar over a frosted sub-nav · footer: none */\n" \
    "/* Hallmark · waive 7b · the stamp declares surface: absolute, the global nav is true black " \
    "and the small controls are true white · the panels over the field are translucent, so the " \
    "paper tint comes from the field behind them rather than a flat white */\n" \
    "/* Hallmark · waive 29 · the ambient field is the wash behind the glass · a blur over a flat " \
    "canvas shows nothing, and the request was frosted glass across the whole local web, so the " \
    "field is the one wash the panels take */\n" \
    "/* Hallmark · answered F23 · the panel is a device console on a local network, never linked " \
    "from a public page, so a link-preview description would have no reader */\n" \
    ":root{" \
    "--blue:#0066cc;--blue-focus:#0071e3;--blue-tint:#f0f6fd;--on-primary:#ffffff;" \
    "--ink:#1d1d1f;--ink-80:#333333;--muted:#6e6e73;--muted-48:#7a7a7a;--ink-faint:#aeaeb2;" \
    "--canvas:#f5f5f7;--surface:#ffffff;--pearl:#fafafc;" \
    "--hairline:#e0e0e0;--divider:#f0f0f0;" \
    "--warm:#b25000;--warm-tint:#fff4e8;--ok:#157347;--ok-tint:#edf7f1;" \
    "--bad:#b3261e;--bad-tint:#fdeeed;" \
    "--hairline-2:#c7c7cc;--fill:#f0f0f2;--fill-soft:rgba(0,0,0,.06);--line-soft:rgba(0,0,0,.08);" \
    "--warn-bg:#fff8e6;--warn-line:#f4e2b8;--warn-ink:#8a6d00;" \
    "--chip:#d2d2d7;--track:#e5e5ea;--dark:#000000;--on-dark:#ffffff;" \
    "--scrim:rgba(0,0,0,.45);--scrim-soft:rgba(0,0,0,.4);" \
    "--nav-frost:rgba(255,255,255,.62);" \
    "--glass:rgba(255,255,255,.62);--glass-line:rgba(0,0,0,.10);" \
    "--glass-blur:saturate(180%) blur(20px);" \
    "--amb-blue:rgba(0,102,204,.14);--amb-sky:rgba(41,151,255,.09);--amb-warm:rgba(178,80,0,.08);" \
    "--r-lg:18px;--r-md:11px;--r-sm:8px;--r-pill:9999px;}" \
    "*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}" \
    "html{overflow-x:clip;background:var(--canvas)}" \
    "body{overflow-x:clip;margin:0;background:transparent;color:var(--ink);font-family:system-ui," \
    "-apple-system,BlinkMacSystemFont,'SF Pro Text','PingFang SC','Microsoft YaHei'," \
    "'Helvetica Neue',Arial,sans-serif;font-size:17px;line-height:1.47;" \
    "letter-spacing:-.374px;-webkit-font-smoothing:antialiased}" \
    /* 环境色场：毛玻璃得有东西可模糊，扁平画布上 blur 看不出效果。 */ \
    /* 固定在视口底层，滚动不动 —— 内容从玻璃下方滑过去，才是毛玻璃的样子。 */ \
    /* 三块色场按百分比定位，互不相交：最坏叠加处的次要文字对比度仍 ≥4.6:1。 */ \
    "body::before{content:\"\";position:fixed;inset:0;z-index:-1;pointer-events:none;" \
    "background:radial-gradient(72% 46% at 10% 4%,var(--amb-blue) 0%,var(--amb-blue) 34%,transparent 66%)," \
    "radial-gradient(64% 40% at 92% 14%,var(--amb-sky) 0%,var(--amb-sky) 30%,transparent 62%)," \
    "radial-gradient(78% 44% at 50% 100%,var(--amb-warm) 0%,var(--amb-warm) 32%,transparent 66%)}" \
    /* 焦点环：所有可聚焦元素都要看得见。键鼠用户看不出来，键盘用户全靠它。 */ \
    ":focus-visible{outline:2px solid var(--blue-focus);outline-offset:2px}" \
    /* 顶部黑色 global nav：44px，SF Pro 12px，链接贴右 */ \
    ".a-nav{background:var(--dark);color:var(--on-dark);padding:0 24px;font-size:12px;letter-spacing:-.12px}" \
    ".a-nav .a-inner{height:44px;max-width:980px;margin:0 auto;display:flex;align-items:center;gap:20px}" \
    ".a-nav .a-brand{color:var(--on-dark);text-decoration:none;opacity:.92;letter-spacing:-.12px}" \
    ".a-nav .a-right{margin-left:auto;display:flex;align-items:center;gap:18px}" \
    ".a-nav a{color:var(--on-dark);text-decoration:none;opacity:.85;display:inline-flex;align-items:center;gap:5px}" \
    ".a-nav a:active{opacity:.6}" \
    ".a-nav svg{width:15px;height:15px;stroke:currentColor;fill:none;stroke-width:1.6;" \
    "stroke-linecap:round;stroke-linejoin:round}" \
    /* 磨砂 sub-nav：52px，产品名 + 右侧页签 */ \
    ".a-subnav{position:sticky;top:0;z-index:30;background:var(--nav-frost);" \
    "-webkit-backdrop-filter:var(--glass-blur);backdrop-filter:var(--glass-blur);" \
    "border-bottom:1px solid var(--line-soft);padding:0 24px}" \
    ".a-subnav .a-inner{max-width:980px;margin:0 auto;min-height:52px;display:flex;" \
    "align-items:center;gap:12px;flex-wrap:wrap}" \
    ".a-subnav .a-title{font-size:21px;font-weight:600;letter-spacing:.231px;white-space:nowrap}" \
    ".a-subnav .a-right{margin-left:auto;display:flex;align-items:center;gap:10px}" \
    ".a-subnav .a-back{color:var(--ink);opacity:.7;display:inline-flex;align-items:center;margin-right:-4px}" \
    ".a-subnav .a-back svg{width:18px;height:18px;stroke:currentColor;fill:none;stroke-width:2;" \
    "stroke-linecap:round;stroke-linejoin:round}" \
    /* 分段控件（页签） */ \
    ".a-tabs{display:inline-flex;padding:2px;background:var(--fill-soft);border-radius:var(--r-pill)}" \
    ".a-tab{border:0;background:transparent;font-family:inherit;font-size:14px;font-weight:600;" \
    "letter-spacing:-.224px;color:var(--ink-80);padding:8px 18px;min-height:36px;" \
    "border-radius:var(--r-pill);cursor:pointer;text-decoration:none;display:inline-flex;" \
    "align-items:center}" \
    ".a-tab.on{background:var(--surface);color:var(--ink)}" \
    /* 窄屏（手机竖屏）上四个页签会挤：缩小左右留白，标题与页签都还放得下 */ \
    "@media (max-width:430px){.a-tab{padding:8px 11px;font-size:13px}}" \
    /* 容器与卡片：卡片用发丝边框，不用阴影 */ \
    ".a-wrap{max-width:980px;margin:0 auto;padding:24px 24px 72px}" \
    ".a-stack{display:flex;flex-direction:column;gap:24px}" \
    /* 卡片：半透明玻璃罩在环境色场上，边框还是发丝线，不用阴影 */ \
    ".a-card{background:var(--glass);border:1px solid var(--glass-line);border-radius:var(--r-lg);" \
    "overflow:hidden;-webkit-backdrop-filter:var(--glass-blur);backdrop-filter:var(--glass-blur)}" \
    /* 按钮：主蓝药丸 / 描边药丸 / 深色工具钮 */ \
    ".a-btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;font-family:inherit;" \
    "font-size:17px;font-weight:400;line-height:1;letter-spacing:-.374px;color:var(--on-primary);background:var(--blue);" \
    "border:0;border-radius:var(--r-pill);padding:11px 22px;min-height:44px;cursor:pointer;text-decoration:none}" \
    ".a-btn:active{transform:scale(.95)}" \
    ".a-btn:focus-visible{outline:2px solid var(--blue-focus);outline-offset:2px}" \
    ".a-btn[disabled]{background:var(--fill);color:var(--muted);box-shadow:none;cursor:default}" \
    ".a-btn.ghost{background:transparent;color:var(--blue);box-shadow:inset 0 0 0 1px var(--blue)}" \
    ".a-btn.outline{background:var(--surface);color:var(--ink);box-shadow:inset 0 0 0 1px var(--hairline)}" \
    ".a-btn.sm{font-size:14px;font-weight:600;letter-spacing:-.224px;padding:8px 15px;" \
    "min-height:34px;border-radius:var(--r-sm)}" \
    ".a-btn svg{width:16px;height:16px;stroke:currentColor;fill:none;stroke-width:1.6;" \
    "stroke-linecap:round;stroke-linejoin:round}" \
    /* 表单 */ \
    ".a-field{width:100%;font-family:inherit;font-size:17px;letter-spacing:-.374px;color:var(--ink);" \
    "padding:12px 16px;min-height:44px;border:1px solid var(--line-soft);border-radius:var(--r-md);" \
    "background:var(--surface)}" \
    ".a-field:focus{outline:none;border-color:var(--blue-focus)}" \
    ".a-field:focus-visible{outline:2px solid var(--blue-focus);outline-offset:1px}" \
    ".a-label{display:block;font-size:14px;font-weight:600;letter-spacing:-.224px;color:var(--ink-80);margin:0 0 10px}" \
    /* 表单分组：字段之间留出呼吸空间，登录页与设置子页共用 */ ".a-fieldgroup{margin-bottom:24px}" \
    ".a-hint{font-size:12px;line-height:1.8;letter-spacing:-.08px;color:var(--muted)}" \
    /* 列表行 */ \
    ".a-row{display:flex;align-items:center;gap:14px;padding:16px 20px;border-bottom:1px solid var(--divider);" \
    "text-decoration:none;color:inherit}" \
    ".a-row:last-child{border-bottom:0}" \
    ".a-row .a-ico{width:44px;height:44px;border-radius:12px;flex:none;display:flex;align-items:center;" \
    "justify-content:center;background:var(--blue-tint);color:var(--blue)}" \
    ".a-row .a-ico svg{width:22px;height:22px;stroke:currentColor;fill:none;stroke-width:1.5;" \
    "stroke-linecap:round;stroke-linejoin:round}" \
    ".a-row .a-tx{flex:1;min-width:0}" \
    ".a-row .a-tx b{display:block;font-size:17px;font-weight:600;letter-spacing:-.374px}" \
    ".a-row .a-tx span{display:block;font-size:14px;font-weight:400;letter-spacing:-.224px;" \
    "color:var(--muted);margin-top:2px}" \
    ".a-row .a-chev{flex:none;color:var(--hairline-2)}" \
    ".a-row .a-chev svg{width:16px;height:16px;stroke:currentColor;fill:none;stroke-width:2;" \
    "stroke-linecap:round;stroke-linejoin:round}" \
    /* 状态药丸：平涂，不描边不投影 */ \
    ".a-tag{display:inline-flex;align-items:center;justify-content:center;padding:5px 14px;" \
    "border-radius:var(--r-pill);font-size:14px;font-weight:600;letter-spacing:-.224px;" \
    "line-height:1.4;white-space:nowrap}" \
    ".a-tag.warm{background:var(--warm-tint);color:var(--warm)}" \
    ".a-tag.ok{background:var(--ok-tint);color:var(--ok)}" \
    ".a-tag.bad{background:var(--bad-tint);color:var(--bad)}" \
    ".a-tag.mute{background:var(--fill);color:var(--muted)}" \
    /* 提示条与错误 */ \
    ".a-warn{background:var(--warn-bg);border:1px solid var(--warn-line);border-radius:var(--r-md);color:var(--warn-ink);" \
    "font-size:14px;line-height:1.6;padding:12px 16px}" \
    ".a-warn a{color:var(--warn-ink)}" \
    ".a-err{color:var(--bad);font-size:14px;line-height:1.6;min-height:20px;margin-top:12px}"\
    ".a-err:empty{display:none}" \
    ".a-suc{color:var(--ok);font-size:14px;line-height:1.6;margin-top:12px}" \
    ".a-suc:empty{display:none}" \
    ".a-hide{display:none}" \
    /* 列表行：温室列表与设置项共用 */ \
    ".a-zrow{display:flex;align-items:center;gap:16px;padding:16px 20px;border-bottom:1px solid var(--divider)}" \
    ".a-zrow:last-child{border-bottom:0}" \
    ".a-zrow .a-zn{font-size:17px;font-weight:600;letter-spacing:-.374px;flex:none;width:104px}" \
    ".a-zrow .a-zt{flex:1;text-align:right;font-size:28px;font-weight:600;letter-spacing:-.374px}" \
    ".a-zrow .a-zt.hot{color:var(--warm)}" \
    ".a-zrow .a-tag{flex:none;min-width:78px}" \
    ".a-empty{padding:48px 24px;text-align:center;font-size:14px;line-height:1.9;color:var(--muted)}" \
    ".a-empty a{color:var(--blue);text-decoration:none}" \
    ".a-dot{display:inline-block;width:7px;height:7px;border-radius:50%;background:var(--hairline-2);margin-right:6px}" \
    ".a-dot.g{background:var(--ok)}" \
    /* 步进行：设置页与回差页共用 */ \
    ".a-mrow{display:flex;align-items:center;gap:12px;padding:16px 20px}" \
    ".a-mrow .a-tx{flex:1;min-width:0}" \
    ".a-mrow .a-tx b{display:block;font-size:17px;font-weight:600;letter-spacing:-.374px}" \
    ".a-mrow .a-tx span{display:block;font-size:14px;letter-spacing:-.224px;color:var(--muted);margin-top:2px}" \
    ".a-mrow .a-val{font-size:17px;font-weight:600;letter-spacing:-.374px;min-width:64px;text-align:right}" \
    ".a-stepbtn{width:44px;height:44px;flex:none;border:1px solid var(--hairline);border-radius:50%;" \
    "background:var(--surface);color:var(--ink);font-family:inherit;font-size:22px;line-height:1;cursor:pointer}" \
    ".a-stepbtn[disabled]{color:var(--muted);background:var(--pearl);cursor:default}" \
    /* 降级动效：系统开了「减弱动态效果」就别转了。内容本来就看得见，不靠动画传信息。 */ \
    "@media(prefers-reduced-motion:reduce){.a-spin{animation:none}" \
    ".a-bar i{animation:none;transform:scaleX(1)}" \
    ".a-btn:active,.a-stepbtn:active,.a-step button:active{transform:none}}" \
    /* 不支持 backdrop-filter 的浏览器退回实心卡片：半透明没有模糊就是一片灰 */ \
    "@supports not ((backdrop-filter:blur(2px)) or (-webkit-backdrop-filter:blur(2px))){" \
    ".a-card{background:var(--surface);border-color:var(--hairline)}" \
    ".a-subnav{background:var(--canvas)}}" \
    "@media(min-width:834px){.a-cols{display:grid;grid-template-columns:1fr 1fr;gap:24px;align-items:start}}" \
    "@media(max-width:833px){.a-subnav .a-title{font-size:19px}}" \
    "@media(max-width:419px){.a-wrap{padding:16px 16px 56px}}"

/* 仪表盘专用样式 */
#define CSS_APPLE_DASH \
    /* 焦点条：目标温度药丸 + 环境温湿度 */ \
    ".a-focus{display:flex;align-items:center;gap:16px;padding:20px;flex-wrap:wrap}" \
    ".a-focus .a-tg{display:inline-flex;align-items:baseline;gap:8px;padding:8px 16px;" \
    "border-radius:var(--r-pill);background:var(--blue-tint);color:var(--blue);font-size:14px;" \
    "font-weight:600;letter-spacing:-.224px;white-space:nowrap;flex:none}" \
    ".a-focus .a-tg b{font-size:28px;font-weight:600;letter-spacing:-.374px}" \
    ".a-focus .a-tg i{font-style:normal;font-size:17px;font-weight:400}" \
    ".a-focus .a-env{margin-left:auto;display:flex;gap:20px;text-align:right}" \
    ".a-focus .a-env b{display:block;font-size:17px;font-weight:600;letter-spacing:-.374px}" \
    ".a-focus .a-env span{display:block;font-size:14px;letter-spacing:-.224px;color:var(--muted);margin-top:2px}" \
    /* 温室行 */ \
    /* 温控焦点区：56px 大字 */ \
    ".a-hero{padding:40px 24px 28px;text-align:center}" \
    ".a-hero .a-cur{font-size:14px;font-weight:600;letter-spacing:-.224px;color:var(--muted)}" \
    ".a-hero .a-big{font-size:56px;font-weight:600;line-height:1.07;letter-spacing:-.28px;margin-top:8px}" \
    ".a-hero .a-big i{font-style:normal;font-size:21px;font-weight:400;color:var(--muted);letter-spacing:.231px}" \
    ".a-hero .a-cap{font-size:14px;color:var(--muted);margin-top:6px}" \
    ".a-hero .a-time{font-size:14px;color:var(--ink-faint);letter-spacing:-.224px;margin-top:10px}" \
    ".a-info{display:flex;margin-top:28px;padding-top:18px;border-top:1px solid var(--divider)}" \
    ".a-info>div{flex:1;text-align:center}" \
    ".a-info b{display:block;font-size:17px;font-weight:600}" \
    ".a-info span{display:block;font-size:14px;letter-spacing:-.224px;color:var(--muted);margin-top:2px}" \
    /* 控制区 */ \
    ".a-ctrl{display:flex;gap:12px;align-items:stretch;margin-top:20px}" \
    ".a-ctrl .a-btn{flex:none}" \
    ".a-step{flex:1;display:flex;align-items:center;justify-content:center;gap:10px}" \
    ".a-step button{width:44px;height:44px;flex:none;border:1px solid var(--hairline);border-radius:50%;" \
    "background:var(--surface);color:var(--ink);font-size:22px;line-height:1;cursor:pointer}" \
    ".a-step button[disabled]{color:var(--muted);background:var(--pearl);cursor:default}" \
    ".a-step .a-lb{font-size:14px;color:var(--muted);letter-spacing:-.224px;white-space:nowrap}" \
    ".a-modes{display:flex;gap:12px;margin-top:20px}" \
    ".a-mode{flex:1;display:flex;flex-direction:column;align-items:center;gap:6px;padding:14px 8px;" \
    "border:1px solid var(--hairline);border-radius:var(--r-md);background:var(--surface);color:var(--muted);" \
    "font-family:inherit;font-size:14px;font-weight:600;letter-spacing:-.224px;cursor:pointer}" \
    ".a-mode svg{width:22px;height:22px;stroke:currentColor;fill:none;stroke-width:1.5;" \
    "stroke-linecap:round;stroke-linejoin:round}" \
    ".a-mode span{display:block}" \
    ".a-mode.on{border-color:var(--blue);color:var(--blue);background:var(--blue-tint)}" \
    /* 连接状态 */ \
    ".a-meta{display:flex;flex-wrap:wrap;gap:8px 20px;padding:14px 20px;font-size:14px;" \
    "letter-spacing:-.224px;color:var(--muted)}" \
    ".a-dot.g{background:var(--ok)}"

/* 登录页专用样式：白底、无卡片边框 —— 标题在上，表单直接跟下来 */
#define CSS_APPLE_LOGIN \
    ".a-login{min-height:100vh;display:flex;align-items:center;justify-content:center;" \
    "padding:48px 20px;background:transparent}" \
    ".a-loginbox{width:100%;max-width:400px}" \
    ".a-loginbox h1{font-size:40px;font-weight:600;line-height:1.1;letter-spacing:-.374px;margin:0 0 6px;text-wrap:balance}" \
    ".a-loginbox .a-sub{font-size:17px;color:var(--muted);margin:0 0 32px}" \
    ".a-loginbox .a-btn{width:100%}"

/* 子页面共用组件：分段控件、星期药丸、小节标题、状态条、居中页、密码框 */
#define CSS_APPLE_SUB \
    /* 分段控件（打开/关闭、每天/自定义） */ \
    ".a-seg{display:inline-flex;padding:2px;background:var(--fill-soft);border-radius:var(--r-md)}" \
    ".a-seg button{border:0;background:transparent;font-family:inherit;font-size:14px;font-weight:600;" \
    "letter-spacing:-.224px;color:var(--ink-80);padding:8px 18px;min-height:36px;border-radius:9px;" \
    "cursor:pointer}" \
    ".a-seg button.on{background:var(--surface);color:var(--ink)}" \
    /* 星期小药丸 */ \
    ".a-chip{border:1px solid var(--hairline);background:var(--surface);border-radius:var(--r-pill);" \
    "padding:0 16px;min-height:36px;font-family:inherit;font-size:14px;font-weight:600;" \
    "letter-spacing:-.224px;color:var(--ink-80);cursor:pointer}" \
    ".a-chip.on{border-color:var(--blue);background:var(--blue-tint);color:var(--blue)}" \
    /* 卡内小节标题 */ \
    ".a-sect{font-size:14px;font-weight:600;letter-spacing:-.224px;color:var(--muted);padding:18px 20px 8px}" \
    /* 状态条（已配置 / 保存失败 / 提示） */ \
    ".a-strip{padding:12px 20px;font-size:14px;letter-spacing:-.224px;border-bottom:1px solid var(--divider);" \
    "background:var(--ok-tint);color:var(--ok)}" \
    ".a-strip.bad{background:var(--bad-tint);color:var(--bad)}" \
    ".a-strip.idle{background:var(--pearl);color:var(--muted)}" \
    /* 居中页（连接中 / 连接成功） */ \
    ".a-center{text-align:center;padding:72px 20px 40px}" \
    ".a-center h1{font-size:40px;font-weight:600;line-height:1.1;letter-spacing:-.374px;margin:0 0 8px;text-wrap:balance}" \
    ".a-center .a-sub{font-size:17px;color:var(--muted);margin:0 0 24px}" \
    ".a-spin{width:34px;height:34px;margin:0 auto 24px;border:3px solid var(--chip);" \
    "border-top-color:var(--blue);border-radius:50%;animation:a-sp 1s linear infinite}" \
    "@keyframes a-sp{to{transform:rotate(360deg)}}" \
    ".a-ok{width:64px;height:64px;margin:0 auto 24px;border-radius:50%;background:var(--ok-tint);" \
    "color:var(--ok);display:flex;align-items:center;justify-content:center}" \
    ".a-ok svg{width:32px;height:32px;stroke:currentColor;fill:none;stroke-width:2;" \
    "stroke-linecap:round;stroke-linejoin:round}" \
    ".a-bar{width:150px;height:3px;background:var(--track);border-radius:2px;margin:28px auto 0;overflow:hidden}" \
    ".a-bar i{display:block;height:100%;background:var(--blue);width:100%;transform:scaleX(0);" \
    "transform-origin:left center;animation:a-fill 3s linear forwards}" \
    "@keyframes a-fill{to{transform:scaleX(1)}}" \
    /* 密码框与页脚细则 */ \
    ".a-pw{position:relative}" \
    ".a-pw .a-field{padding-right:64px}" \
    ".a-eye{position:absolute;right:8px;top:50%;transform:translateY(-50%);border:0;background:none;" \
    "color:var(--blue);font-family:inherit;font-size:14px;font-weight:600;letter-spacing:-.224px;" \
    "padding:6px 8px;margin:0;min-height:0;cursor:pointer}" \
    ".a-foot{margin-top:20px;font-size:14px;line-height:1.6;color:var(--muted);letter-spacing:-.224px}" \
    /* 页内说明文字 */ \
    ".a-intro{font-size:14px;color:var(--muted);letter-spacing:-.224px;margin:0 0 16px;line-height:1.6}"

/* ------------------------------------------------------------------ */
/* 会话页专用（只有 /chat 一页引用，不塞进 CSS_APPLE —— 那个宏被 11 个页面内联，
   加 1KB 就是 11KB flash） */
#define CSS_APPLE_CHAT \
    /* 气泡流：用户靠右（蓝底白字），模型靠左（浅灰底） */ \
    ".a-chat{max-height:52vh;overflow-y:auto;padding:16px 20px;display:flex;" \
    "flex-direction:column;gap:10px}" \
    ".a-bubble{max-width:82%;padding:10px 14px;border-radius:16px;font-size:15px;line-height:1.5;" \
    "letter-spacing:-.224px;white-space:pre-wrap;word-break:break-word}" \
    ".a-bubble.me{align-self:flex-end;background:var(--blue);color:var(--on-primary);" \
    "border-bottom-right-radius:4px}" \
    ".a-bubble.ai{align-self:flex-start;background:var(--fill);color:var(--ink);" \
    "border-bottom-left-radius:4px}" \
    /* 输入条：输入框自己长高，按钮固定宽 */ \
    ".a-composer{display:flex;gap:10px;padding:12px 20px 16px;align-items:flex-end;" \
    "border-top:1px solid var(--divider)}" \
    ".a-composer .a-field{flex:1;resize:none;min-height:44px}" \
    ".a-composer .a-btn{flex:none;min-width:72px}" \
    /* 任务列表：一张卡片 = 一条需求；打架的卡片描红边 */ \
    ".a-taskcard{border-top:1px solid var(--divider);padding:16px 20px}" \
    ".a-taskcard:first-child{border-top:0}" \
    ".a-taskcard.clash{background:var(--bad-tint)}" \
    ".a-thead{display:flex;align-items:center;gap:10px;flex-wrap:wrap}" \
    ".a-tseq{display:inline-flex;align-items:center;justify-content:center;min-width:22px;" \
    "height:22px;border-radius:11px;background:var(--fill);color:var(--muted);" \
    "font-size:13px;font-weight:600}" \
    ".a-tname{font-size:16px;font-weight:600;letter-spacing:-.224px;color:var(--ink)}" \
    ".a-tsrc{font-size:13px;color:var(--muted);margin:6px 0 8px;line-height:1.5}" \
    ".a-trule{font-size:14px;line-height:1.6;color:var(--ink-80);letter-spacing:-.224px}" \
    ".a-trule i{font-style:normal;color:var(--muted)}" \
    ".a-tbtn{display:flex;gap:8px;margin-top:12px}" \
    ".a-tbtn button{border:1px solid var(--hairline);background:var(--surface);" \
    "border-radius:var(--r-pill);padding:0 14px;min-height:34px;font-family:inherit;" \
    "font-size:13px;font-weight:600;color:var(--ink-80);cursor:pointer}" \
    ".a-tbtn button.del{color:var(--bad);border-color:var(--bad-tint)}"

/* 内联线性图标（stroke=currentColor，跟随所在容器的文字颜色）            */
/* ------------------------------------------------------------------ */

#define SVG_GEAR \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><circle cx='12' cy='12' r='3'/><path d='M19.4 15a1.65 1.65 0 0 0 .33 1.82" \
    "l.06.06a2 2 0 0 1-2.83 2.83l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 0 1-4 0" \
    "v-.09A1.65 1.65 0 0 0 9 19.4a1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 0 1-2.83-2.83l.06-.06a1.65 1.65" \
    " 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 0 1 0-4h.09A1.65 1.65 0 0 0 4.6 9a1.65 1.65 0 0 0-.33-1.82" \
    "l-.06-.06a2 2 0 0 1 2.83-2.83l.06.06a1.65 1.65 0 0 0 1.82.33H9a1.65 1.65 0 0 0 1-1.51V3a2 2 0 0 1 4 0" \
    "v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 0 1 2.83 2.83l-.06.06a1.65 1.65" \
    " 0 0 0-.33 1.82V9a1.65 1.65 0 0 0 1.51 1H21a2 2 0 0 1 0 4h-.09a1.65 1.65 0 0 0-1.51 1z'/></svg>"

/* 模型配置：对话气泡里三个点 —— 模型是用来对话的 */
#define SVG_SPARK \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M21 12a8 8 0 0 1-8 8H7l-4 3V12a8 8 0 0 1 8-8h2a8 8 0 0 1 8 8z'/>" \
    "<path d='M9 11h.01M12 11h.01M15 11h.01'/></svg>"

#define SVG_CHEVRON \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M9 18l6-6-6-6'/></svg>"

#define SVG_SLIDERS \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M4 6h10M18 6h2M4 12h2M10 12h10M4 18h8M16 18h4'/><circle cx='16' cy='6' r='2'/>" \
    "<circle cx='8' cy='12' r='2'/><circle cx='14' cy='18' r='2'/></svg>"

#define SVG_WIFI \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M2 9a15 15 0 0 1 20 0'/><path d='M5 12.5a10 10 0 0 1 14 0'/>" \
    "<path d='M8.5 16a5.5 5.5 0 0 1 7 0'/><path d='M12 19.5h.01'/></svg>"

#define SVG_LEAF \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M4 20c0-7 5-13 16-14-1 11-7 16-13 16H4z'/><path d='M4 20c3-4 6-7 11-9'/></svg>"

#define SVG_WRENCH \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M14.7 6.3a1 1 0 0 0 0 1.4l1.6 1.6a1 1 0 0 0 1.4 0l3.77-3.77a6 6 0 0 1-7.94 7.94" \
    "l-6.91 6.91a2.12 2.12 0 0 1-3-3l6.91-6.91a6 6 0 0 1 7.94-7.94l-3.76 3.76z'/></svg>"

#define SVG_CLOUD \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M17.5 19a4.5 4.5 0 0 0 .5-8.97A6 6 0 0 0 6.2 11.2 3.9 3.9 0 0 0 7 19h10.5z'/></svg>"

#define SVG_KEY \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><circle cx='7.5' cy='15.5' r='4.5'/><path d='M10.7 12.3L21 2'/><path d='M17 6l3 3'/></svg>"

#define SVG_CLOCK \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><circle cx='12' cy='12' r='9'/><path d='M12 7v5l3 2'/></svg>"

#define SVG_TARGET \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><circle cx='12' cy='12' r='9'/><circle cx='12' cy='12' r='3.5'/></svg>"

#define SVG_SUN \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><circle cx='12' cy='12' r='4'/><path d='M12 2v2M12 20v2M4.9 4.9l1.4 1.4" \
    "M17.7 17.7l1.4 1.4M2 12h2M20 12h2M4.9 19.1l1.4-1.4M17.7 6.3l1.4-1.4'/></svg>"

#define SVG_MOON \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M21 12.8A9 9 0 1 1 11.2 3a7 7 0 0 0 9.8 9.8z'/></svg>"

#define SVG_POWER \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M12 3v9'/><path d='M18.4 6.6a9 9 0 1 1-12.8 0'/></svg>"

#define SVG_ARROWLEFT \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M15 18l-6-6 6-6'/></svg>"

/* 固件升级用的上传箭头（设置页入口与升级页） */
#define SVG_UPLOAD \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M12 16V4'/><path d='M7 9l5-5 5 5'/>" \
    "<path d='M4 17v2a1 1 0 0 0 1 1h14a1 1 0 0 0 1-1v-2'/></svg>"

/* 断开网络的 WiFi 图标（配网页「仅本地使用」） */
#define SVG_OFFLINE \
    "<svg viewBox='0 0 24 24' aria-hidden='true'><path d='M2 9a15 15 0 0 1 20 0'/><path d='M5 12.5a10 10 0 0 1 14 0'/>" \
    "<path d='M8.5 16a5.5 5.5 0 0 1 7 0'/><path d='M3 3l18 18'/></svg>"

/* 对勾（连接成功页）。属性用双引号：这段会被拼进 JS 的单引号字符串里 */
#define SVG_CHECK \
    "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"M20 6L9 17l-5-5\"/></svg>"

/* 锁（配网页的热点行）。同样用双引号，会拼进 JS 字符串 */
#define SVG_LOCK_JS \
    "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><rect x=\"5\" y=\"11\" width=\"14\" height=\"9\" rx=\"2\"/>" \
    "<path d=\"M8 11V8a4 4 0 0 1 8 0v3\"/></svg>"

/* 长按 BOOT 键的确认框。
 *
 * 这段内容由 send_page() 注入到每个页面的 </body> 之前，所以任何页面都能弹出来。
 * send_page() 是全部页面的唯一出口，改这一处即可全覆盖 ——
 * 包括未登录的登录页：忘了密码的人正停在那一页，确认框必须出现在那里。
 *
 * 写成变量而不是宏，是为了让 tools/check_page_js.py 能把它当成一个页面
 * 一块儿做 JS 语法检查（那个工具只认 static const char * 的形式）。
 *
 * 遮罩样式沿用 /debug 页的写法（display 切换），保持视觉一致。
 *
 * 三个按钮对应三种动作：
 *   只恢复初始密码 —— 只动口令，其它设置和 WiFi 都不碰，不重启
 *   恢复出厂设置   —— 清掉用户改过的设置与 WiFi，设备会重启
 *   取消           —— 什么都不做
 */
static const char *HTML_FACTORY_RESET =
    "<style>"
    ".frmsk{position:fixed;left:0;top:0;right:0;bottom:0;z-index:200;"
    "background:rgba(0,0,0,.5);display:none;align-items:center;"
    "justify-content:center;padding:24px}"
    ".frmsk.frshow{display:flex}"
    ".frbox{width:100%;max-width:360px;background:var(--surface);border:1px solid var(--hairline);"
    "border-radius:18px;padding:24px 22px;text-align:center}"
    ".frbox h2{font-size:17px;font-weight:600;letter-spacing:-.374px;margin:0 0 8px;color:var(--ink)}"
    ".frbox p{font-size:14px;color:var(--muted);line-height:1.6;margin:0 0 18px}"
    /* 按钮样式必须写全，而且类名要带自己的前缀。
       各页面都定义了 .warn / .sec 这类通用类名：登录页的 .warn 是橙色提示条的
       样式（会把字染成深黄），配网页的 .warn 干脆是 display:none（按钮会消失），
       定时页的 .sec 又带 padding 和 border-bottom。共用类名必被页面样式盖掉。 */
    ".frbox button{display:block;width:100%;margin-top:10px;font-family:inherit;"
    "font-size:17px;letter-spacing:-.374px;border:0;border-radius:9999px;padding:11px 22px;"
    "min-height:44px;background:var(--blue);color:var(--on-primary);cursor:pointer}"
    ".frbox button:active{transform:scale(.95)}"
    ".frbox button.frwarn{background:var(--surface);color:var(--bad);box-shadow:inset 0 0 0 1px var(--hairline)}"
    ".frbox button.frsec{background:var(--fill);color:var(--ink)}"
    "</style>"
    "<div class=\"frmsk\" id=\"frmsk\"><div class=\"frbox\">"
    "<h2>检测到长按 BOOT 键</h2>"
    "<p>设备上的 BOOT 键被长按了。要执行哪个操作？</p>"
    "<button id=\"frPwd\">只恢复初始密码</button>"
    "<button id=\"frFac\" class=\"frwarn\">恢复出厂设置</button>"
    "<button id=\"frCancel\" class=\"frsec\">取消</button>"
    "</div></div>"
    "<script>"
    "(function(){"
    "var sk=document.getElementById('frmsk');if(!sk)return;"
    "var shown=false;"
    "function show(){if(shown)return;shown=true;sk.className='frmsk frshow';}"
    "function hide(){shown=false;sk.className='frmsk';}"
    "function act(a){return fetch('/api/factory-reset',{method:'POST',"
    "headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:new URLSearchParams({action:a})}).then(function(r){return r.json();});}"
    "document.getElementById('frCancel').onclick=function(){"
    "act('cancel').then(function(){hide();});};"
    "document.getElementById('frPwd').onclick=function(){act('password').then(function(d){"
    "hide();alert(d.ok?'密码已恢复为初始口令 123456':(d.msg||'操作失败'));});};"
    "document.getElementById('frFac').onclick=function(){act('factory').then(function(d){"
    "hide();alert(d.ok?'设备正在恢复出厂设置，即将重启':(d.msg||'操作失败'));});};"
    "function poll(){fetch('/api/factory-reset').then(function(r){return r.json();})"
    ".then(function(d){if(d&&d.pending)show();}).catch(function(){});}"
    "poll();setInterval(poll,2000);"
    "})();"
    "</script>";

/* -------------------------- 配网页 -------------------------- */

/* 列出附近热点的配网页。已连上路由器时这个页面兼作「切换 WiFi」入口，
   顶部多一条返回设置页的链接；提交表单走 POST /wifi。 */
static const char *PAGE_PROVISION_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>配置网络 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    /* 使用方式：两个可点的条目 */
    ".a-use{display:flex;align-items:center;gap:14px;padding:16px 20px;"
    "border-top:1px solid var(--divider);cursor:pointer}"
    ".a-use:active{background:var(--blue-tint)}"
    ".a-use .a-ico{width:44px;height:44px;border-radius:12px;flex:none;display:flex;"
    "align-items:center;justify-content:center;background:var(--blue-tint);color:var(--blue)}"
    ".a-use .a-ico svg{width:22px;height:22px;stroke:currentColor;fill:none;stroke-width:1.5;"
    "stroke-linecap:round;stroke-linejoin:round}"
    ".a-use .a-tx{flex:1;min-width:0}"
    ".a-use .a-tx b{display:block;font-size:17px;font-weight:600;letter-spacing:-.374px}"
    ".a-use .a-tx span{display:block;font-size:14px;color:var(--muted);margin-top:2px;"
    "line-height:1.5;letter-spacing:-.224px}"
    /* 网络列表卡片的头部 */
    ".a-top{display:flex;align-items:center;gap:12px;padding:14px 20px;"
    "border-bottom:1px solid var(--divider)}"
    ".a-top span{flex:1;font-size:14px;color:var(--muted);letter-spacing:-.224px}"
    /* 热点行 */
    ".a-ap{border-bottom:1px solid var(--divider)}"
    ".a-ap:last-child{border-bottom:0}"
    ".a-ap.sel{background:var(--blue-tint)}"
    ".a-aprow{display:flex;align-items:center;gap:12px;padding:14px 20px;cursor:pointer}"
    ".a-nm{flex:1;font-size:17px;letter-spacing:-.374px;overflow:hidden;text-overflow:ellipsis;"
    "white-space:nowrap}"
    ".a-rs{font-size:14px;color:var(--muted);letter-spacing:-.224px}"
    ".a-lock{flex:none;color:var(--muted);display:inline-flex}"
    ".a-lock svg{width:14px;height:14px;stroke:currentColor;fill:none;stroke-width:1.6;"
    "stroke-linecap:round;stroke-linejoin:round}"
    ".a-badge{flex:none;font-size:12px;color:var(--ok);background:var(--ok-tint);"
    "border-radius:var(--r-pill);padding:3px 10px;letter-spacing:-.08px}"
    /* 选中某个热点后展开的密码表单 */
    ".a-apform{padding:0 20px 18px}"
    ".a-apform .a-field{margin-bottom:14px}"
    ".a-apform .a-btn+.a-btn{margin-top:10px}"
    /* 当前连接条 */
    ".a-curbox{padding:12px 20px;border-bottom:1px solid var(--divider);font-size:14px;"
    "color:var(--ok);background:var(--ok-tint);display:flex;align-items:center;gap:8px;"
    "letter-spacing:-.224px}"
    ".a-backlink{display:block;padding:14px 20px;font-size:14px;color:var(--blue);"
    "text-decoration:none;letter-spacing:-.224px}"
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/wifi-cancel\" id=\"backtop\" style=\"display:none\" aria-label=\"返回设置\">"
    SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\" id=\"ptitle\">配置网络</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-warn\" id=\"warn\" style=\"display:none\"></div>"
    /* 已经在本地模式时给出说明：切换使用方式只发生在配网页，
       此刻用户看到的就是「当前是本地模式，要联网就往下选网络」。 */
    "<div class=\"a-warn\" id=\"lmode\" style=\"display:none\">"
    "当前是本地模式（不联网）。选「连接路由器」并填写密码即可联网。</div>"
    /* 使用方式：联网是首选，放第一张；仅本地是备选，放第二张。
       两张卡片是并列的入口，不做成互斥的标签页 ——
       用户可能先看联网那栏，回头又改主意要本地。 */
    "<div class=\"a-card\" id=\"modecard\">"
    "<div class=\"a-sect\">使用方式</div>"
    "<div class=\"a-use\" id=\"uNet\"><div class=\"a-ico\">" SVG_WIFI "</div>"
    "<div class=\"a-tx\"><b>连接路由器（联网使用）</b>"
    "<span>连上路由器后用设备屏幕上的 IP 访问；小程序与定时功能需要联网</span>"
    "</div></div>"
    "<div class=\"a-use\" id=\"uLocal\"><div class=\"a-ico\">" SVG_OFFLINE "</div>"
    "<div class=\"a-tx\"><b>仅本地使用（不联网）</b>"
    "<span>设备只开自己的热点，手机连上后输入管理密码就能控温，不需要路由器</span>"
    "</div></div></div>"
    /* 网络列表：点「连接路由器」才展开 */
    "<div class=\"a-card\" id=\"netcard\" style=\"display:none\">"
    "<div class=\"a-top\"><span id=\"cnt\">正在扫描附近网络…</span>"
    "<button class=\"a-btn sm\" id=\"rf\">刷新</button></div>"
    "<div class=\"a-curbox\" id=\"curbox\" style=\"display:none\">"
    "<span class=\"a-dot g\"></span>当前连接：<span id=\"curssid\">--</span></div>"
    "<div id=\"list\"><div class=\"a-ap\"><div class=\"a-aprow\">"
    "<span class=\"a-nm\">正在扫描附近网络…</span></div></div></div>"
    "<a class=\"a-backlink\" id=\"backmode\" style=\"display:none\" href=\"#\" "
    "onclick=\"backToMode();return false;\">‹ 返回使用方式选择</a></div>"
    "<p class=\"a-foot\">"
    "配网热点：multi-zone-thermo &nbsp; 地址：" WIFI_PROV_AP_IP "</p>"
    "</div></div><script>" JS_PWD
    /* 从设置页进来的「WiFi 配置」（/wifi-setup）只负责换网络，
       不再问一次「本地还是联网」—— 使用方式已经在配网阶段定过了。
       这个选择只在首次配网（/）与本地模式（/setup）时出现。 */
    "var PICK_MODE=(location.pathname!=='/wifi-setup');"
    "if(!PICK_MODE){"
    "document.getElementById('modecard').style.display='none';"
    "document.getElementById('netcard').style.display='block';"
    "document.getElementById('ptitle').textContent='选择要连接的 WiFi 网络';}"
    /* 点「连接路由器」才展开网络列表；点「仅本地使用」跳登录页 ——
       管理密码在那儿输，登录成功设备就切到本地模式。 */
    "document.getElementById('uNet').onclick=function(){"
    "document.getElementById('modecard').style.display='none';"
    "document.getElementById('netcard').style.display='block';"
    "document.getElementById('backmode').style.display='block';"
    "document.getElementById('ptitle').textContent='选择要连接的 WiFi 网络';"
    /* 扫描期间 SoftAP 发不出信标（单射频），手机会当场掉线。
       所以列表默认不扫，等用户点了「连接路由器」真要用列表时再扫。 */
    "scan();};"
    "document.getElementById('uLocal').onclick=function(){"
    "location.href='/login?local=1';};"
    "function backToMode(){"
    "if(!PICK_MODE)return;"
    "document.getElementById('netcard').style.display='none';"
    "document.getElementById('backmode').style.display='none';"
    "document.getElementById('modecard').style.display='block';"
    "document.getElementById('ptitle').textContent='先选这台设备要怎么用';}"
    "var list=[];var sel=-1;var selSsid='';var scanning=false;var pwVal='';" \
    "var curSsid='';var curPw='';var savedSsid='';"
    /* 已是本地模式时把提示摆在最前面，并把「仅本地使用」标成当前状态，
       免得用户以为还得再选一次。 */
    "fetch('/api/status').then(function(r){return r.json();}).then(function(d){"
    "if(d&&d.local){"
    "document.getElementById('lmode').style.display='block';"
    "document.getElementById('uLocal').querySelector('.a-tx b')"
    ".textContent='仅本地使用（当前使用方式）';}});"
    "function esc(s){return s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/\"/g,'&quot;');}"
    "function setCur(s){curSsid=s;var b=document.getElementById('curbox');"
    "if(s){b.style.display='block';document.getElementById('curssid').textContent=s;}"
    "else{b.style.display='none';}}"
    "function draw(){var h='';for(var i=0;i<list.length;i++){var a=list[i];"
    "var isCur=(curSsid&&a.ssid===curSsid);"
    /* 已保存但当前没连着（本地模式 / 刚断网）：单独标一下，
       它仍然给「连接」按钮，不能当成「已连接」给「断开连接」。 */
    "var isSaved=(!isCur&&savedSsid&&a.ssid===savedSsid);"
    "h+='<div class=\"a-ap'+(i===sel?' sel':'')+'\" data-i=\"'+i+'\">';"
    "h+='<div class=\"a-aprow\"><span class=\"a-dot'+(a.secure?'':' g')+'\"></span>';"
    "h+='<span class=\"a-nm\">'+esc(a.ssid)+'</span>';"
    "if(isCur){h+='<span class=\"a-badge\">已连接</span>';}"
    "else if(isSaved){h+='<span class=\"a-badge\">已保存</span>';}"
    "h+='<span class=\"a-lock\">'+(a.secure?'" SVG_LOCK_JS "':'')+'</span>';"
    "h+='<span class=\"a-rs\">'+a.rssi+' dBm</span></div>';"
    "if(i===sel){h+='<div class=\"a-apform\">';"
    "h+='<label class=\"a-label\">WiFi 密码</label>';"
    "h+='<div class=\"a-pw\"><input class=\"a-field\" id=\"pw\" type=\"password\" value=\"'+esc(pwVal)+'\" placeholder=\"'+((isCur||isSaved)?'已保存的密码':'若加密网络请输入密码')+'\" autocomplete=\"off\">';"
    "h+='<button type=\"button\" class=\"a-eye\" id=\"eye\" aria-label=\"显示密码\">显示</button></div>';"
    /* 已经连着的那个网络：给「断开连接」，不给「连接」——
       再点一次连接只是把同样的凭据重连一遍，没有意义。 */
    "if(isCur){h+='<button class=\"a-btn\" id=\"disc\">断开连接</button>';}"
    "else{h+='<button class=\"a-btn\" id=\"go\">连接</button>';}"
    "h+='<button class=\"a-btn outline\" id=\"back\">取消</button></div>';}"
    "h+='</div>';}"
    "if(!list.length){h='<div class=\"a-ap\"><div class=\"a-aprow\"><span class=\"a-nm\" style=\"color:var(--muted)\">'+(scanning?'正在扫描附近网络…':'未扫描到无线网络，点击右上角刷新重试')+'</span></div></div>';}"
    "document.getElementById('list').innerHTML=h;"
    "document.getElementById('cnt').textContent=list.length?('共 '+list.length+' 个网络'):''; "
    "var rows=document.querySelectorAll('.a-ap');"
    "for(var k=0;k<rows.length;k++){(function(el){el.onclick=function(ev){"
    "if(ev.target.closest('.a-apform'))return;"
    "var i=parseInt(el.getAttribute('data-i'),10);"
    "if(isNaN(i)||i>=list.length)return;"
    "if(i!==sel)pwVal='';sel=i;selSsid=list[i].ssid;"
    /* 点已连接或已保存的那个网络：把已保存的密码取回来预填进密码框。
       默认仍是密文，点「显示」才看得到明文。 */
    "if((curSsid&&list[i].ssid===curSsid)||(savedSsid&&list[i].ssid===savedSsid)){"
    "if(curPw){pwVal=curPw;}"
    "else{fetch('/api/wifi').then(function(r){return r.json();}).then(function(d){"
    "curPw=d.password||'';pwVal=curPw;draw();});}}"
    "draw();};})(rows[k]);}"
    "var pw=document.getElementById('pw');"
    "if(pw){pw.onclick=function(ev){ev.stopPropagation();};pw.oninput=function(){pwVal=this.value;};}"
    "var eye=document.getElementById('eye');"
    "if(eye){eye.onclick=function(ev){ev.stopPropagation();var p=document.getElementById('pw');"
    "if(!p)return;var show=p.type==='password';p.type=show?'text':'password';"
    "this.textContent=show?'隐藏':'显示';this.setAttribute('aria-label',show?'隐藏密码':'显示密码');"
    "p.focus();};}"
    "var go=document.getElementById('go');"
    "if(go){go.onclick=function(ev){ev.stopPropagation();submit();};}"
    /* 断开连接：设备会清掉凭据、回到配网模式，手机随即连不上它了 */
    "var disc=document.getElementById('disc');"
    "if(disc){disc.onclick=function(ev){ev.stopPropagation();"
    "disc.disabled=true;disc.textContent='正在断开…';"
    "fetch('/api/wifi/disconnect',{method:'POST'}).then(function(r){return r.json();})"
    ".then(function(d){var w=document.getElementById('warn');w.style.display='block';"
    /* 提示条样式由 .a-warn 的令牌决定，这里不再内联写死颜色 */
    "w.textContent='已断开连接。手机请改连设备热点 multi-zone-thermo（" WIFI_PROV_AP_IP "）重新配网。';})"
    ".catch(function(){disc.disabled=false;disc.textContent='断开连接';});};}"
    "var back=document.getElementById('back');"
    "if(back){back.onclick=function(ev){ev.stopPropagation();sel=-1;selSsid='';pwVal='';draw();};}"
    "}"
    "function submit(){var b=document.getElementById('go');if(!b||sel<0)return;"
    "b.textContent='正在提交…';b.style.opacity=.6;"
    "fetch('/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:'ssid='+encodeURIComponent(list[sel].ssid)+'&password='+encodeURIComponent(pwVal)})"
    ".then(function(){"
    /* 提交后设备会收掉配网热点把射频让给 STA，手机随即断线，
       所以这里不能再跳转（跳过去也刷不出来）。改成就地提示，
       让用户把手机连回自己的路由器，新 IP 看设备屏幕。 */
    "var w=document.getElementById('warn');w.style.display='block';"
    "w.textContent='正在切换到新网络，手机会断开与设备热点的连接。'+"
    "'请把手机连回你自己的路由器，设备连上后屏幕上会显示新的 IP 地址。'+"
    "'若切换失败，30 秒后设备会重新开启热点 multi-zone-thermo，可在 " WIFI_PROV_AP_IP " 重新配置。';"
    "b.textContent='切换中…';b.disabled=true;})"
    ".catch(function(){b.textContent='连接';b.style.opacity=1;b.disabled=false;});}"
    "function scan(){var btn=document.getElementById('rf');btn.disabled=true;btn.textContent='扫描中…';"
    "scanning=true;document.getElementById('cnt').textContent='正在扫描附近网络…';draw();"
    "function poll(){fetch('/api/scan').then(function(r){return r.json();}).then(function(d){"
    "if(d.scanning){setTimeout(poll,700);return;}"
    "scanning=false;list=d.list;sel=-1;setCur(d.current||'');"
    "if(selSsid){for(var i=0;i<list.length;i++){if(list[i].ssid===selSsid){sel=i;break;}}}"
    "draw();btn.disabled=false;btn.textContent='刷新';}).catch(function(){"
    "scanning=false;"
    "document.getElementById('cnt').textContent='扫描失败';"
    "document.getElementById('list').innerHTML='<div class=\"a-ap\"><div class=\"a-aprow\"><span class=\"a-nm\" style=\"color:var(--muted)\">扫描失败，点击右上角刷新重试</span></div></div>';"
    "btn.disabled=false;btn.textContent='刷新';});}"
    "poll();}"
    "document.getElementById('rf').onclick=scan;"
    "fetch('/api/status').then(function(r){return r.json();}).then(function(d){"
    "if(d.connected){document.getElementById('backtop').style.display='inline-flex';}"
    "if(d.connected&&d.ssid){setCur(d.ssid);}"
    /* 没连着的时候（本地模式 / 刚断网）也把「上次保存的那个网络」标出来，
       点它就能自动预填已存的密码 —— 否则用户得靠手打，打错就是 reason=15。
       注意它不是「当前连接」，所以只标「已保存」，按钮仍是「连接」。 */
    "else{fetch('/api/wifi').then(function(r){return r.json();}).then(function(w){"
    "if(w&&w.ok&&w.ssid){savedSsid=w.ssid;draw();}});}"
    "if(d.error&&d.error!=='无'){var w=document.getElementById('warn');"
    "w.style.display='block';w.textContent='上次连接失败：'+d.error;}});"
    /* /wifi-setup 一进来就是要选网络，直接扫；/setup 只选使用方式，不扫 */
    "if(!PICK_MODE){scan();}"
    "</script></body></html>";

/* -------------------------- 连接中 -------------------------- */

/* 等待路由器握手的过渡页：靠 meta refresh 每 3 秒重载一次，
   每次重载都拉一次 /api/status，把连接失败原因显示出来。 */
static const char *PAGE_CONNECTING_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<meta http-equiv=\"refresh\" content=\"3\">"
    "<title>正在连接</title><style>" CSS_APPLE CSS_APPLE_SUB
    "</style></head><body><div class=\"a-center\">"
    "<div class=\"a-spin\"></div>"
    "<h1>正在连接网络</h1>"
    "<p class=\"a-sub\">请稍候，正在与路由器握手…</p>"
    "<p class=\"a-err\" id=\"e\"></p>"
    "<p class=\"a-intro\">设备连上路由器后会关闭热点，手机会断开与设备的连接。<br>"
    "请把手机连回路由器，用设备屏幕上显示的新 IP 访问。</p>"
    "<a class=\"a-btn ghost\" href=\"/wifi-setup\">连不上？重新选择网络</a>"
    "</div><script>"
    "fetch('/api/status').then(function(r){return r.json();}).then(function(d){"
    "if(d.error&&d.error!=='无'){document.getElementById('e').textContent=d.error;}"
    "});"
    "</script></body></html>";

/* -------------------------- 连接成功 -------------------------- */

/* 连接成功页：显示刚拿到的 IP，3 秒后由脚本跳回 / 进入主面板。
   服务端这边的状态机也只停留 SUCCESS_HOLD_MS，两边保持一致。 */
static const char *PAGE_SUCCESS_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>连接成功</title><style>" CSS_APPLE CSS_APPLE_SUB
    "</style></head><body><div class=\"a-center\">"
    "<div class=\"a-ok\">" SVG_CHECK "</div>"
    "<h1>网络连接成功</h1>"
    "<p class=\"a-sub\" id=\"ip\"></p>"
    "<p class=\"a-sub\">3 秒后自动进入控制面板…</p>"
    "<div class=\"a-bar\"><i></i></div>"
    "</div><script>"
    "fetch('/api/status').then(function(r){return r.json();}).then(function(d){"
    "document.getElementById('ip').textContent='IP 地址：'+d.ip;});"
    "setTimeout(function(){location.href='/';},3000);"
    "</script></body></html>";

/* -------------------------- 主面板 -------------------------- */

/* 主面板，两个页签：
 *   - 实时数据：6 个温室的当前温度（正在加热的显示红字）加热状态徽标（加热中/已达标），
 *     页头的整机目标温度只作展示，不可改
 *   - 温室配置：整机目标温度、模式、整机开关、±1℃ 调温
 * 脚本每 4 秒轮询一次 /api/status 刷新数据。
 * 页头的齿轮按钮跳到 /wifi-setup 改连别的网络。
 * 模式按钮只有 0 自动 / 3 制热 / 5 节能 三档：设备只能加热，
 * 物模型里的 2 制冷、4 通风 对本机没有意义，因此 MODES 里虽然列全了但不可点。 */
static const char *PAGE_DASHBOARD_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_DASH CSS_APPLE_CHAT
    "</style></head><body>"
    /* 黑色 global nav：44px，右侧设置与退出 */
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "<div class=\"a-right\">"
    "<a id=\"sw\" href=\"/settings\" aria-label=\"设置\">" SVG_GEAR "</a>"
    "</div></div></nav>"
    /* 磨砂 sub-nav：页面名 + 页签分段控件 */
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<span class=\"a-title\">多温区温控</span>"
    "<div class=\"a-right\"><div class=\"a-tabs\">"
    "<button class=\"a-tab on\" id=\"t1\" onclick=\"tab('d')\">实时数据</button>"
    "<button class=\"a-tab\" id=\"t2\" onclick=\"tab('c')\">温室配置</button>"
    "<button class=\"a-tab\" id=\"t3\" onclick=\"tab('k')\">模型会话</button>"
    "<button class=\"a-tab\" id=\"t4\" onclick=\"tab('z')\">任务列表</button>"
    "</div></div></div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-warn\" id=\"pw\" style=\"display:none\">"
    "还在使用初始密码 123456，<a href=\"/password\">点这里改掉</a></div>"
    /* 本地模式提示：设备不联网，小程序与定时都用不了，得说清楚 */
    "<div class=\"a-warn\" id=\"lwarn\" style=\"display:none\">"
    "本地模式：设备不连接路由器，只能通过设备热点访问。"
    "小程序和定时功能需要联网，当前不可用。"
    "<a href=\"/setup\">点这里连接路由器</a></div>"
    /* 实时数据：焦点条（目标温度 + 环境温湿度）+ 温室列表 */
    "<div class=\"a-card\" id=\"vd\">"
    "<div class=\"a-focus\">"
    "<span class=\"a-tg\" id=\"tg\">目标温度 <b>--</b> <i>℃</i></span>"
    "<div class=\"a-env\">"
    "<div><b id=\"envT\">--</b><span>环境温度</span></div>"
    "<div><b id=\"envH\">--</b><span>环境湿度</span></div>"
    "</div></div>"
    "<div id=\"zones\"></div>"
    "</div>"
    /* 温室配置：温控焦点区 */
    "<div class=\"a-card a-hide\" id=\"vc\"><div class=\"a-hero\">"
    "<div class=\"a-cur\" id=\"cst\">--</div>"
    "<div class=\"a-big\"><span id=\"ctg\">--</span><i>℃</i></div>"
    "<div class=\"a-cap\">目标温度</div>"
    "<div class=\"a-time\" id=\"ctm\">--</div>"
    "<div class=\"a-info\">"
    "<div><b id=\"cmo\">--</b><span>模式</span></div>"
    "<div><b id=\"cpw\">--</b><span>电源</span></div>"
    "<div><b id=\"csh\">--</b><span>状态</span></div>"
    "</div>"
    "<div class=\"a-ctrl\">"
    "<button class=\"a-btn outline\" id=\"cpow\" onclick=\"tpower()\">"
    "<span>" SVG_POWER "</span><span id=\"cpowt\">开关</span></button>"
    "<div class=\"a-step\"><button onclick=\"tstep(-1)\">−</button>"
    "<span class=\"a-lb\">温度</span><button id=\"tup\" onclick=\"tstep(1)\">+</button></div>"
    "</div>"
    "<div class=\"a-modes\">"
    "<button class=\"a-mode\" id=\"m0\" onclick=\"setmode(0)\">" SVG_TARGET "<span>自动</span></button>"
    "<button class=\"a-mode\" id=\"m3\" onclick=\"setmode(3)\">" SVG_SUN "<span>制热</span></button>"
    "<button class=\"a-mode\" id=\"m5\" onclick=\"setmode(5)\">" SVG_MOON "<span>节能</span></button>"
    "</div>"
    "</div></div>"
    /* 定时设置入口：只在「温室配置」页签里出现 */
    "<div class=\"a-card a-hide\" id=\"vt\">"
    "<a class=\"a-row\" href=\"/timer\">"
    "<span class=\"a-ico\">" SVG_CLOCK "</span>"
    "<span class=\"a-tx\"><b>定时设置</b><span>到点自动开关整机温控</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a></div>"
    /* 模型会话：第三个页签，卡片里直接是对话区 —— 不做成独立页面，
       免得用户点进去还要退出来 */
    "<div class=\"a-card a-hide\" id=\"vk\">"
    "<div class=\"a-strip idle\" id=\"st\">读取中…</div>"
    "<div class=\"a-chat\" id=\"log\">"
    "<div class=\"a-empty\">问点什么，比如「现在多少度」</div>"
    "</div>"
    "<div class=\"a-composer\">"
    "<textarea class=\"a-field\" id=\"q\" rows=\"2\""
    " placeholder=\"Enter 发送，Shift+Enter 换行\"></textarea>"
    "<button class=\"a-btn\" id=\"sb\" onclick=\"send()\">发送</button>"
    "</div></div>"
    /* 任务列表：第四个页签。一张卡片 = 一条需求 */
    "<div class=\"a-card a-hide\" id=\"vz\">"
    "<div class=\"a-strip idle\" id=\"tst\">读取中…</div>"
    "<div id=\"tlist\"></div>"
    "</div>"
    /* 连接状态 */
    "<div class=\"a-card\"><div class=\"a-meta\">"
    "<span><span class=\"a-dot g\" id=\"dw\"></span>WiFi <span id=\"mw\">--</span></span>"
    "<span><span class=\"a-dot\" id=\"dm\"></span>MQTT <span id=\"mm\">--</span></span>"
    "<span>IP <span id=\"mi\">--</span></span>"
    "</div></div>"
    "</div></div><script>" JS_HELPERS
    "var cur={};"
    "var MODES={0:'自动',2:'制冷',3:'制热',4:'通风',5:'节能'};"
    "function tab(k){"
    /* 只能切 hide，不能把 card 一起抹掉：className 是整体赋值，
       写成 '' 会把卡片的白底/圆角/边框一并去掉，页面看着像散架。 */
    "document.getElementById('vd').className=k==='d'?'a-card':'a-card a-hide';"
    "document.getElementById('vc').className=k==='c'?'a-card':'a-card a-hide';"
    "document.getElementById('vt').className=k==='c'?'a-card':'a-card a-hide';"
    "document.getElementById('vk').className=k==='k'?'a-card':'a-card a-hide';"
    "document.getElementById('vz').className=k==='z'?'a-card':'a-card a-hide';"
    "document.getElementById('t1').className=k==='d'?'a-tab on':'a-tab';"
    "document.getElementById('t2').className=k==='c'?'a-tab on':'a-tab';"
    "document.getElementById('t3').className=k==='k'?'a-tab on':'a-tab';"
    "document.getElementById('t4').className=k==='z'?'a-tab on':'a-tab';"
    "document.getElementById('tg').style.display=(k==='c'?'none':'');"
    /* 任务页签不做轮询：进页刷一次，操作后刷一次（切页签时拉一次） */
    "if(k==='z'){loadTasks();}}"
    "function setmode(m){post('/api/mode',{mode:m}).then(load);}"
    /* 主面板的整机开关直接生效，不弹二次确认（调试页那边有单独的确认挡板） */
    "function tpower(){"
    "if(cur.power===undefined)return;"   /* 状态还没拿到，别猜 */
    "post('/api/power',{on:(cur.power?0:1)}).then(load);}"
    /* 到上限就不再发请求：用户再怎么按「+」也加不上去 */
    "function tstep(d){"
    "if(d>0&&cur.target>=cur.maxt)return;"
    "post('/api/target',{value:(cur.target+d)}).then(load);}"
    /* 只渲染启用的温室。每次轮询整块重画（最多 6 行、没有可交互控件），
       用户在设置里改了启用集合，刷新后行数自动跟着变。 */
    "function rows(list){var h='';"
    "list.forEach(function(z){if(!z.en)return;"
    "var bad=z.temp<-50;"
    "h+='<div class=\"a-zrow\"><div class=\"a-zn\">'+esc(z.name)+'</div>'+"
    "'<div class=\"a-zt'+(z.hot?' hot':'')+'\">'+"
    "(bad?'--':z.temp.toFixed(1)+'℃')+'</div>'+"
    "'<div>'+(bad?"
    "'<span class=\"a-tag bad\">传感器异常</span>':(z.hot?"
    "'<span class=\"a-tag warm\">加热中</span>':'<span class=\"a-tag ok\">已达标</span>'))+'</div></div>';});"
    "if(!h){h='<div class=\"a-empty\">还没有启用任何温室<br>'+"
    "'<a href=\"/zones\">去启用要使用的温室</a></div>';}"
    "return h;}"
    "function load(){api('/api/status').then(function(d){"
    "cur=d;"
    "document.getElementById('zones').innerHTML=rows(d.zones);"
    /* 环境温湿度：读数无效时显示 --，别显示 0℃ 让人以为测到了 */
    "document.getElementById('envT').textContent=d.envOk?d.envT.toFixed(1)+'℃':'--';"
    "document.getElementById('envH').textContent=d.envOk?d.envH.toFixed(1)+'%':'--';"
    "var hot=d.zones.some(function(z){return z.hot;});"
    "var tg=document.getElementById('tg');"
    "if(tg){tg.innerHTML='目标温度 <b>'+d.target.toFixed(0)+'</b> <i>℃</i>';}"
    "document.getElementById('ctg').textContent=d.target.toFixed(0);"
    /* 到上限就把「+」置灰 */
    "var tup=document.getElementById('tup');"
    "if(tup){tup.disabled=(d.target>=d.maxt);}"
    "document.getElementById('cst').textContent=MODES[d.mode]||'自动';"
    "document.getElementById('cmo').textContent=MODES[d.mode]||'自动';"
    "document.getElementById('cpw').textContent=d.power?'开启':'关闭';"
    "document.getElementById('csh').textContent=!d.power?'已关闭':(hot?'加热中':'已达标');"
    "var pw=document.getElementById('cpow');"
    /* 开启=蓝色实心，关闭=灰色描边 */
    "pw.className='a-btn'+(d.power?'':' outline');"
    "document.getElementById('cpowt').textContent=d.power?'已开启':'已关闭';"
    "document.getElementById('ctm').textContent='更新于 '+new Date().toLocaleString('zh-CN');"
    "[0,3,5].forEach(function(m){"
    "var b=document.getElementById('m'+m);"
    "if(b){b.className='a-mode'+(d.mode===m?' on':'');}});"
    "document.getElementById('mw').textContent=d.ssid||'--';"
    "document.getElementById('mm').textContent=d.mqtt?'已连接':'未连接';"
    "document.getElementById('mi').textContent=d.ip;"
    /* 本地模式的提示条：状态是设备给的，每 4 秒刷新一次 */
    "var lw=document.getElementById('lwarn');"
    "if(lw){lw.style.display=d.local?'block':'none';}"
    "document.getElementById('dw').className='a-dot '+(d.connected?'g':'');"
    "document.getElementById('dm').className='a-dot '+(d.mqtt?'g':'');"
    "if(d.state==='success'||d.state==='connecting'){location.href='/'+d.state;}"
    "});}"
    "load();setInterval(load,4000);"
    /* ---------------- 模型会话（第三个页签） ---------------- */
    "var busy=false,shown='';"
    "function st(t,c){var e=document.getElementById('st');"
    "e.className='a-strip'+(c||'');e.textContent=t;}"
    "function bubble(who,text){"
    "var log=document.getElementById('log');"
    "var empty=log.querySelector('.a-empty');if(empty)empty.remove();"
    "var d=document.createElement('div');"
    "d.className='a-bubble '+(who==='me'?'me':'ai');"
    "d.textContent=text;"
    "log.appendChild(d);log.scrollTop=log.scrollHeight;return d;}"
    "function send(){"
    "if(busy)return;"
    "var q=document.getElementById('q');var t=q.value.trim();"
    "if(!t){st('先写点什么','');return;}"
    "bubble('me',t);q.value='';busy=true;shown='';"
    "document.getElementById('sb').disabled=true;st('模型正在回答…','');"
    "var ai=bubble('ai','…');"
    /* 提问走 JSON：表单编码会把一个汉字变成 9 字节，512 字节上限根本不够 */
    "api('/api/chat',{method:'POST',"
    "headers:{'Content-Type':'application/json'},body:JSON.stringify({text:t})})"
    ".then(function(d){"
    "if(d.ok){poll(ai);return;}"
    "ai.textContent=d.msg||'发不出去';"
    "st(d.msg||'发不出去',' bad');"
    "busy=false;document.getElementById('sb').disabled=false;});}"
    "function poll(ai){"
    "api('/api/chat/poll').then(function(d){"
    "if(d.text&&d.text!==shown){shown=d.text;ai.textContent=d.text;"
    "var log=document.getElementById('log');log.scrollTop=log.scrollHeight;}"
    "if(!d.done){setTimeout(function(){poll(ai);},250);return;}"
    "busy=false;document.getElementById('sb').disabled=false;"
    "st(d.error?('出错了：'+d.text):'回答完了',d.error?' bad':'');"
    "if(!d.text)ai.textContent='（模型没有回话）';});}"
    "function clearAll(){"
    "if(busy){st('正在回答，等它答完再清','');return;}"
    "post('/api/chat/clear',{}).then(function(d){"
    "if(!d.ok)return;"
    "document.getElementById('log').innerHTML="
    "'<div class=\"a-empty\">问点什么，比如「现在多少度」</div>';"
    "st('已清空','');});}"
    /* Enter 发送、Shift+Enter 换行 */
    "document.getElementById('q').addEventListener('keydown',function(e){"
    "if(e.key==='Enter'&&!e.shiftKey){e.preventDefault();send();}});"
    "api('/api/llm').then(function(d){"
    "if(!d.configured){"
    "st('还没配置模型，去「设置 → 模型配置」填一个 API Key','');"
    "document.getElementById('sb').disabled=true;}"
    "else{st('已连接 '+d.model+' · 模型只能读状态，不能改设置','');}});"
    /* 口令还是初始值时提醒一次 */
    "api('/api/auth').then(function(a){"
    "if(a&&a.default_password){document.getElementById('pw').style.display='block';}});"
    /* 带 ?tab=c 进来时直接切到「温室配置」页签（定时设置页的返回链接用得上） */
    "if(/[?&]tab=c/.test(location.search)){tab('c');}"
    "if(/[?&]tab=k/.test(location.search)){tab('k');}"
    "if(/[?&]tab=z/.test(location.search)){tab('z');}"
    /* ---------------- 任务列表（第四个页签） ---------------- */
    "function loadTasks(){api('/api/tasks').then(function(d){"
    "var st=document.getElementById('tst');"
    "if(!d.count){st.className='a-strip idle';"
    "st.textContent='还没有任务 —— 去「模型会话」跟模型说一句，比如「温度低于 20 度就开 3 号」';"
    "document.getElementById('tlist').innerHTML='';return;}"
    "st.className='a-strip'+(d.conflicts.length?' bad':'');"
    "st.textContent=d.count+' 条任务'"
    "+(d.conflicts.length?(' · 有 '+d.conflicts.length+' 对在打架：'+pairs(d.conflicts)):'');"
    "document.getElementById('tlist').innerHTML=renderTasks(d);});}"
    "function pairs(c){return c.map(function(p){return p.a+'×'+p.b;}).join('、');}"
    "function renderTasks(d){var h='';"
    "d.tasks.forEach(function(t){"
    "var clash=d.conflicts.some(function(p){return p.a===t.seq||p.b===t.seq;});"
    "h+='<div class=\"a-taskcard'+(clash?' clash':'')+'\">';"
    "h+='<div class=\"a-thead\"><span class=\"a-tseq\">'+t.seq+'</span>'"
    "+'<span class=\"a-tname\">'+esc(t.title)+'</span>'"
    "+'<span class=\"a-tag'+(t.paused?' bad':'')+'\">'+(t.paused?'已暂停':esc(t.type))+'</span></div>';"
    "if(t.source){h+='<div class=\"a-tsrc\">'+esc(t.source)+'</div>';}"
    "t.rules.forEach(function(r){"
    "h+='<div class=\"a-trule\"><i>'+esc(r.when)+'</i> → '+esc(r.act)+'</div>';});"
    "h+='<div class=\"a-tbtn\">'"
    "+'<button onclick=\"tpause('+t.seq+','+(t.paused?0:1)+')\">'"
    "+(t.paused?'恢复':'暂停')+'</button>'"
    "+'<button class=\"del\" onclick=\"tdel('+t.seq+')\">删除</button></div>';"
    "h+='</div>';});"
    "return h;}"
    "function tpause(seq,p){post('/api/task/pause',{seq:seq,paused:p}).then(loadTasks);}"
    "function tdel(seq){"
    "if(!confirm('删掉第 '+seq+' 条任务？'))return;"
    "post('/api/task/delete',{seq:seq}).then(loadTasks);}"
    "</script></body></html>";

/* -------------------------- 设置页 -------------------------- */

/* 齿轮按钮进来的设置页。放各个功能入口，将来加新功能只往这里加一张卡。 */
static const char *PAGE_SETTINGS_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>设置 - multi_zone_thermo</title><style>" CSS_APPLE
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/\" aria-label=\"返回主面板\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">设置</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-card\"><div class=\"a-mrow\">"
    "<div class=\"a-tx\"><b>最高温度</b><span>目标温度不能超过这个值（0~100℃）</span></div>"
    "<button class=\"a-stepbtn\" onclick=\"mstep(-1)\">−</button>"
    "<span class=\"a-val\" id=\"mv\">--</span>"
    "<button class=\"a-stepbtn\" id=\"mup\" onclick=\"mstep(1)\">+</button>"
    "</div></div>"
    "<div class=\"a-card\">"
    "<a class=\"a-row\" href=\"/hyst\">"
    "<span class=\"a-ico\">" SVG_SLIDERS "</span>"
    "<span class=\"a-tx\"><b>模式回差</b><span>设置自动 / 制热 / 节能三个模式的回差</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a>"
    "<a class=\"a-row\" href=\"/wifi-setup\">"
    "<span class=\"a-ico\">" SVG_WIFI "</span>"
    "<span class=\"a-tx\"><b>WiFi 配置</b><span>查看当前网络、切换到别的路由器</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a>"
    "<a class=\"a-row\" href=\"/zones\">"
    "<span class=\"a-ico\">" SVG_LEAF "</span>"
    "<span class=\"a-tx\"><b>启用的温室</b><span>只使用实际接线的温室，未启用的不显示、不加热</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a>"
    "<a class=\"a-row\" href=\"/debug\">"
    "<span class=\"a-ico\">" SVG_WRENCH "</span>"
    "<span class=\"a-tx\"><b>继电器调试</b><span>手动开关每个温室的加热继电器</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a>"
    "<a class=\"a-row\" href=\"/aliyun\">"
    "<span class=\"a-ico\">" SVG_CLOUD "</span>"
    "<span class=\"a-tx\"><b>阿里云接入</b><span>填写设备三元组，连接物联网平台</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a>"
    "<a class=\"a-row\" href=\"/llm\">"
    "<span class=\"a-ico\">" SVG_SPARK "</span>"
    "<span class=\"a-tx\"><b>模型配置</b><span>选择模型厂商、填写 API Key、测试连通</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a>"
    "<a class=\"a-row\" href=\"/ota\">"
    "<span class=\"a-ico\">" SVG_UPLOAD "</span>"
    "<span class=\"a-tx\"><b>固件升级</b><span>上传新的 app 固件，设备自己重启切换</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a>"
    "<a class=\"a-row\" href=\"/password\">"
    "<span class=\"a-ico\">" SVG_KEY "</span>"
    "<span class=\"a-tx\"><b>管理密码</b><span>修改网页登录密码</span></span>"
    "<span class=\"a-chev\">" SVG_CHEVRON "</span></a>"
    "</div>"
    /* 退出登录放在页面最下面，单独一个按钮，不跟其它设置项混在一张卡片里 ——
       它是「离开当前身份」的动作，跟「改设置」不是一回事。
       点下去直接跳 /logout，不再弹确认框。 */
    "<a class=\"a-btn outline\" style=\"width:100%\" href=\"/logout\">退出登录</a>"
    "</div></div>"
    "<script>" JS_HELPERS
    "var mx=0;"
    "function sv(v){mx=v;document.getElementById('mv').textContent=v+'℃';"
    "document.getElementById('mup').disabled=(v>=100);}"
    "function load(){api('/api/status').then(function(d){sv(d.maxt);});}"
    "function mstep(d){post('/api/maxt',{value:(mx+d)}).then(load);}"
    "load();"
    "</script>"
    "</body></html>";

/* -------------------------- 阿里云接入页 -------------------------- */

/* 阿里云的三元组：编译期可写进 main/aliyun_key.h（不入 git），量产时在
   本页录入覆盖，存进 NVS。NVS 优先于编译期值。 */
static const char *PAGE_ALIYUN_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>阿里云接入 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/settings\" aria-label=\"返回设置\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">阿里云接入</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-card\">"
    "<div class=\"a-strip idle\" id=\"st\" style=\"display:none\">尚未配置</div>"
    "<div style=\"padding:24px 20px\">"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"pk\">ProductKey（产品标识）</label>"
    "<input class=\"a-field\" id=\"pk\" placeholder=\"如 k26mfdknpS0\"></div>"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"dn\">DeviceName（设备名，同一产品下唯一）</label>"
    "<input class=\"a-field\" id=\"dn\" placeholder=\"如 SmartHub6\"></div>"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"ds\">DeviceSecret（设备密钥）</label>"
    "<div class=\"a-pw\"><input class=\"a-field\" id=\"ds\" type=\"password\""
    " placeholder=\"已配置则留空即可；换密钥时粘贴新的\">"
    "<button class=\"a-eye\" type=\"button\" onclick=\"tog()\">显示</button></div></div>"
    "<button class=\"a-btn\" id=\"sb\" style=\"width:100%\" onclick=\"save()\">保存并重连</button>"
    "</div></div>"
    "<p class=\"a-foot\">三项只存在设备本地（NVS），不会上传到任何服务器。<br>"
    "设备密钥是敏感信息，不要截图或转发。<br>"
    "密钥留空表示沿用已保存的那一份（编译期写入或上次录入的）。</p>"
    "</div></div>"
    "<script>" JS_HELPERS
    "function load(){api('/api/aliyun').then(function(d){"
    "if(d.pk)document.getElementById('pk').value=d.pk;"
    "if(d.dn)document.getElementById('dn').value=d.dn;"
    "var st=document.getElementById('st');"
    "st.style.display='block';"
    "st.className='a-strip'+(d.configured?'':' idle');"
    /* 密钥不再回显，只告诉用户「已经配过了」 */
    "st.textContent=d.configured?"
    "(d.ds_set?'设备密钥已配置，留空即不修改':'已配置，保存后将用新值重连')"
    ":'尚未配置';});}"
    /* 明文/密文切换 */
    "function tog(){var i=document.getElementById('ds');"
    "var e=document.getElementById('eye');"
    "if(i.type==='password'){i.type='text';e.textContent='隐藏';}"
    "else{i.type='password';e.textContent='显示';}}"
    "function save(){var b=document.getElementById('sb');b.disabled=true;"
    "var st=document.getElementById('st');st.className='a-strip';"
    "st.textContent='保存中…';"
    "post('/api/aliyun',{"
    "pk:document.getElementById('pk').value.trim(),"
    "dn:document.getElementById('dn').value.trim(),"
    "ds:document.getElementById('ds').value.trim()})"
    ".then(function(d){"
    "st.className='a-strip'+(d.ok?'':' bad');"
    "st.textContent=d.ok?'已保存，正在重连':'保存失败：'+(d.msg||'');"
    "b.disabled=false;});}"
    "load();"
    "</script></body></html>";
/* -------------------------- 模型配置页 -------------------------- */

/* 厂商下拉只是省事：选中一家就自动填好接口地址与模型名，填错了也能改。
   接口都是 OpenAI 兼容的 /chat/completions，所以换厂商不用改固件。

   模型名只预填公开且稳定的；豆包与千问的模型名各账号不同（豆包还要填推理接入点 ID），
   留空让用户按厂商文档填 —— 猜一个填进去只会让人以为配好了。 */
static const char *PAGE_LLM_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>模型配置 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/settings\" aria-label=\"返回设置\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">模型配置</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-card\">"
    "<div class=\"a-strip idle\" id=\"st\">读取中…</div>"
    "<div style=\"padding:24px 20px\">"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"vd\">模型厂商</label>"
    "<select class=\"a-field\" id=\"vd\" onchange=\"pick()\">"
    "<option value=\"minimax\">MiniMax</option>"
    "<option value=\"deepseek\">DeepSeek</option>"
    "<option value=\"glm\">智谱 GLM</option>"
    "<option value=\"kimi\">Kimi</option>"
    "<option value=\"doubao\">豆包（火山方舟）</option>"
    "<option value=\"qwen\">千问</option>"
    "<option value=\"custom\">自定义</option>"
    "</select></div>"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"md\">模型名</label>"
    "<input class=\"a-field\" id=\"md\" placeholder=\"按厂商文档填写\"></div>"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"ep\">接口地址</label>"
    "<input class=\"a-field\" id=\"ep\" placeholder=\"https://…/v1/chat/completions\"></div>"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"ky\">API Key</label>"
    "<div class=\"a-pw\"><input class=\"a-field\" id=\"ky\" type=\"password\""
    " placeholder=\"已配置则留空即可；换 Key 时粘贴新的\">"
    "<button class=\"a-eye\" type=\"button\" onclick=\"togglePwd('ky',this)\">显示</button>"
    "</div></div>"
    "<button class=\"a-btn outline\" id=\"tb\" style=\"width:100%;margin-bottom:10px\""
    " onclick=\"test()\">测试连接</button>"
    "<button class=\"a-btn\" id=\"sb\" style=\"width:100%\" onclick=\"save()\">保存</button>"
    "</div></div>"
    "<p class=\"a-foot\">Key 只存在设备本地（NVS），不会上传到任何服务器。<br>"
    "留空表示沿用已保存的那一份。<br>"
    "「测试连接」不保存任何东西，可以先试再存。</p>"
    "</div></div>"
    "<script>" JS_HELPERS JS_PWD
    /* 厂商 → 默认接口地址与模型名。空串表示「这一项不替你填」。 */
    "var VENDORS={"
    "minimax:{url:'https://api.minimax.cn/v1/chat/completions',model:'MiniMax-M3.1-Flash'},"
    "deepseek:{url:'https://api.deepseek.com/v1/chat/completions',model:'deepseek-chat'},"
    "glm:{url:'https://open.bigmodel.cn/api/paas/v4/chat/completions',model:'glm-4-flash'},"
    "kimi:{url:'https://api.moonshot.cn/v1/chat/completions',model:'moonshot-v1-8k'},"
    "doubao:{url:'https://ark.cn-beijing.volces.com/api/v3/chat/completions',model:''},"
    "qwen:{url:'https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions',model:''},"
    "custom:{url:'',model:''}};"
    "function pick(){var d=VENDORS[document.getElementById('vd').value];"
    "if(!d)return;"
    "if(d.url)document.getElementById('ep').value=d.url;"
    "if(d.model)document.getElementById('md').value=d.model;}"
    "function load(){api('/api/llm').then(function(d){"
    "var st=document.getElementById('st');"
    "st.className='a-strip'+(d.configured?'':' idle');"
    "st.textContent=d.configured?"
    "('已配置 · '+d.model+'（Key 末四位 '+d.suffix+'）'):'尚未配置 API Key';"
    "if(d.vendor)document.getElementById('vd').value=d.vendor;"
    "document.getElementById('ep').value=d.endpoint||'';"
    "document.getElementById('md').value=d.model||'';"
    "document.getElementById('ky').value='';});}"
    "function collect(){return{"
    "vendor:document.getElementById('vd').value,"
    "key:document.getElementById('ky').value.trim(),"
    "endpoint:document.getElementById('ep').value.trim(),"
    "model:document.getElementById('md').value.trim()};}"
    /* 测试是异步的：handler 只负责起任务，结果靠轮询取 —— 在 httpd 里等模型会爆栈 */
    "function test(){var b=document.getElementById('tb');b.disabled=true;"
    "var st=document.getElementById('st');st.className='a-strip idle';"
    "st.textContent='测试中…';"
    "post('/api/llm/test',collect()).then(function(d){"
    "if(!d.ok){st.className='a-strip bad';st.textContent=d.msg||'测试没发出去';"
    "b.disabled=false;return;}wait();});}"
    "function wait(){api('/api/llm/test').then(function(d){"
    "if(!d.done){setTimeout(wait,300);return;}"
    "var st=document.getElementById('st');"
    "st.className='a-strip'+(d.ok?'':' bad');"
    "st.textContent=d.ok?('连接正常，模型回复：'+d.reply):('连不上：'+d.error);"
    "document.getElementById('tb').disabled=false;});}"
    "function save(){var b=document.getElementById('sb');b.disabled=true;"
    "post('/api/llm',collect()).then(function(d){"
    "var st=document.getElementById('st');"
    "st.className='a-strip'+(d.ok?'':' bad');"
    "st.textContent=d.ok?'已保存':('保存失败：'+(d.msg||''));"
    "b.disabled=false;if(d.ok)load();});}"
    "load();"
    "</script></body></html>";

/* -------------------------- 登录页 -------------------------- */

/* 登录页：设备的所有页面与接口都要先过这一关。
   用户名固定 admin，初始密码 123456，登录后到「设置 → 管理密码」改掉。
   页面上明写初始密码 —— 设备刚出厂时用户只有这一条线索，
   靠猜是猜不出来的。 */
static const char *PAGE_LOGIN_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>登录 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB CSS_APPLE_LOGIN
    "</style></head><body><div class=\"a-login\"><div class=\"a-loginbox\">"
    "<h1>多温区温控</h1>"
    "<p class=\"a-sub\" id=\"lsub\">请先登录</p>"
    "<div class=\"a-warn\" id=\"w\" style=\"display:none;margin-bottom:24px\">"
    "当前仍在使用出厂初始密码 123456，谁都猜得到，请登录后立刻改掉。</div>"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"u\">用户名</label>"
    "<input class=\"a-field\" id=\"u\" value=\"admin\" readonly></div>"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"p\">密码</label>"
    "<div class=\"a-pw\"><input class=\"a-field\" id=\"p\" type=\"password\" placeholder=\"请输入管理密码\">"
    "<button class=\"a-eye\" type=\"button\" onclick=\"togglePwd('p',this)\">显示</button></div></div>"
    "<button class=\"a-btn\" id=\"sb\" onclick=\"login()\">登录</button>"
    "<div class=\"a-err\" id=\"e\"></div>"
    "<p class=\"a-foot\">用户名是 admin，初始密码是 123456。<br>"
    "登录后请到「设置 → 管理密码」改成自己的密码。</p>"
    "</div></div><script>"
    JS_PWD
    /* 从配网页的「仅本地使用」跳过来时带着 ?local=1：
       登录成功设备就切到本地模式（只开热点、不连路由器）。
       配网模式平时是禁止登录的，这条路径要放行 —— 用户是自己选的本地模式。 */
    "var TO_LOCAL=(location.search.indexOf('local=1')>=0);"
    "if(TO_LOCAL){"
    "document.getElementById('lsub').textContent='登录后设备进入「仅本地使用」模式';"
    "document.getElementById('sb').textContent='登录并进入本地模式';}"
    "function login(){"
    "var b=document.getElementById('sb');"
    "var e=document.getElementById('e');"
    "b.disabled=true;e.textContent='';"
    "fetch('/login'+location.search,{method:'POST',"
    "headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:new URLSearchParams({u:document.getElementById('u').value,"
    "p:document.getElementById('p').value})})"
    ".then(function(r){return r.json();})"
    ".then(function(d){"
    "if(d.ok){location.href='/';return;}"
    /* 分号不能出现在 .catch 前面 —— 拼出来是 "...;});.catch(...)"，
       分号把 Promise 链切断，".catch" 变成一条以点开头的非法语句，
       整段 script 直接抛 SyntaxError 不执行，按钮点了毫无反应。 */
    "b.disabled=false;e.textContent=d.msg||'登录失败';})"
    ".catch(function(){b.disabled=false;e.textContent='请求失败，请重试';});}"
    "document.getElementById('p').addEventListener('keydown',function(ev){"
    "if(ev.key==='Enter'){login();}});"
    /* 初始密码还在用就提醒一句 —— 这个提示本身不含任何敏感信息 */
    "fetch('/api/auth').then(function(r){return r.json();}).then(function(d){"
    "if(d&&d.default_password){document.getElementById('w').style.display='block';}});"
    "</script></body></html>";

/* -------------------------- 修改管理密码页 -------------------------- */

/* 改密码页：要填当前密码，改完当前会话保留、其它会话全部作废。 */
static const char *PAGE_PASSWORD_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>管理密码 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/settings\" aria-label=\"返回设置\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">管理密码</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-card\" style=\"padding:24px\">"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"n1\">新密码（至少 4 位）</label>"
    "<div class=\"a-pw\"><input class=\"a-field\" id=\"n1\" type=\"password\" placeholder=\"新密码\">"
    "<button class=\"a-eye\" type=\"button\" onclick=\"togglePwd('n1',this)\">显示</button></div></div>"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"n2\">确认新密码</label>"
    "<div class=\"a-pw\"><input class=\"a-field\" id=\"n2\" type=\"password\" placeholder=\"再输一遍新密码\">"
    "<button class=\"a-eye\" type=\"button\" onclick=\"togglePwd('n2',this)\">显示</button></div></div>"
    "<button class=\"a-btn\" id=\"sb\" style=\"width:100%\" onclick=\"save()\">保存新密码</button>"
    "<div class=\"a-err\" id=\"e\"></div>"
    "<div class=\"a-suc\" id=\"k\"></div>"
    "</div>"
    "<p class=\"a-foot\">用户名固定是 admin，改不了。<br>"
    "改完密码所有设备都要重新登录，请记住新密码，忘了只能擦 flash 重来。</p>"
    "</div></div><script>"
    JS_PWD
    "function save(){"
    "var b=document.getElementById('sb');"
    "var e=document.getElementById('e');"
    "var k=document.getElementById('k');"
    "var n1=document.getElementById('n1').value;"
    "var n2=document.getElementById('n2').value;"
    "e.textContent='';k.textContent='';"
    "if(n1!==n2){e.textContent='两次输入的新密码不一致';return;}"
    "if(n1.length<4){e.textContent='新密码至少 4 位';return;}"
    "b.disabled=true;"
    "fetch('/api/password',{method:'POST',"
    "headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:new URLSearchParams({new1:n1})})"
    /* 会话过期时接口回 401，页面要跳登录页而不是提示「修改失败」 */
    ".then(function(r){"
    "if(r.status===401){location.href='/login';return null;}"
    "return r.json();})"
    ".then(function(d){"
    "if(!d)return;"
    "b.disabled=false;"
    "if(d.ok){k.textContent='已修改，请用新密码重新登录';"
    "document.getElementById('n1').value='';"
    "document.getElementById('n2').value='';"
    /* 后端改完会作废全部会话，这里跳回登录页重新用新口令登录 */
    "setTimeout(function(){location.href='/login';},1200);}"
    /* 分号不能出现在 .catch 前面（理由同登录页） */
    "else{e.textContent=d.msg||'修改失败';}})"
    ".catch(function(){b.disabled=false;e.textContent='请求失败，请重试';});}"
    "</script></body></html>";

/* -------------------------- 固件升级页 -------------------------- */

/* 本地 OTA：选一个 app 固件（.bin）上传，设备写进另一个 app 分区后重启。
   上传期间不能断电 —— 写一半断电不会变砖（当前分区还在，启动分区也没改），
   但这次升级就白做了，得重传。 */
static const char *PAGE_OTA_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>固件升级 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/settings\" aria-label=\"返回设置\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">固件升级</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-card\" style=\"padding:24px\">"
    "<div class=\"a-fieldgroup\"><span class=\"a-label\">当前版本</span>"
    "<div class=\"a-field\" id=\"v\">--</div></div>"
    "<div class=\"a-fieldgroup\"><span class=\"a-label\">正在运行的分区</span>"
    "<div class=\"a-field\" id=\"p\">--</div></div>"
    "<div class=\"a-fieldgroup\"><span class=\"a-label\">升级写入的分区</span>"
    "<div class=\"a-field\" id=\"n\">--</div></div>"
    "</div>"
    "<div class=\"a-card\" style=\"padding:24px\">"
    "<div class=\"a-fieldgroup\"><label class=\"a-label\" for=\"f\">固件文件（.bin）</label>"
    "<input class=\"a-field\" id=\"f\" type=\"file\" accept=\".bin\"></div>"
    "<button class=\"a-btn\" id=\"sb\" style=\"width:100%\" onclick=\"up()\">开始升级</button>"
    "<div class=\"a-err\" id=\"e\"></div>"
    "<div class=\"a-suc\" id=\"k\"></div>"
    "</div>"
    "<p class=\"a-foot\">只上传 app 固件（build/multi_zone_thermo.bin），"
    "不要上传 bootloader 或分区表。<br>"
    "升级期间不能断电；新固件起不来时设备会自动退回现在这个版本。</p>"
    "</div></div><script>"
    "function load(){"
    "fetch('/api/ota')"
    ".then(function(r){"
    "if(r.status===401){location.href='/login';return null;}"
    "return r.json();})"
    ".then(function(d){"
    "if(!d)return;"
    "document.getElementById('v').textContent=d.version;"
    "document.getElementById('p').textContent=d.running;"
    "document.getElementById('n').textContent=d.next?d.next+'（'+(d.next_size/1048576).toFixed(1)+' MB）':'无';})"
    ".catch(function(){});}"
    "function up(){"
    "var f=document.getElementById('f').files[0];"
    "var b=document.getElementById('sb');"
    "var e=document.getElementById('e');"
    "var k=document.getElementById('k');"
    "e.textContent='';k.textContent='';"
    "if(!f){e.textContent='请先选择固件文件';return;}"
    "if(!/\\.bin$/i.test(f.name)){e.textContent='只能上传 .bin 固件';return;}"
    "if(!confirm('升级期间不能断电，确定开始？'))return;"
    "b.disabled=true;k.textContent='上传中，请勿断电…';"
    "fetch('/api/ota',{method:'POST',"
    "headers:{'Content-Type':'application/octet-stream'},body:f})"
    ".then(function(r){"
    "if(r.status===401){location.href='/login';return null;}"
    "return r.json();})"
    ".then(function(d){"
    "if(!d)return;"
    "if(d.ok){k.textContent='升级成功，设备正在重启，请稍后刷新页面';}"
    "else{b.disabled=false;e.textContent=d.msg||'升级失败';}})"
    ".catch(function(){b.disabled=false;e.textContent='请求中断或设备已重启';});}"
    "load();"
    "</script></body></html>";

/* -------------------------- 启用的温室页 -------------------------- */

/* 设备预留 6 路，但用户手上不一定接满。只勾上实际接了加热器的温室，
   其余的当作不存在：不显示、不加热、不上报。
   点一下立即生效（与主面板的开关/模式一致），没有「保存」按钮。 */
static const char *PAGE_ZONES_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>启用的温室 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    /* 状态药丸按钮：直接把当前状态写在按钮上，蓝=在用、灰=没用。
       比开关滑块更好认 —— 它明确是个按钮，点了会切状态。 */
    ".a-pill{flex:none;min-width:92px;padding:0 18px;min-height:36px;border-radius:var(--r-pill);"
    "border:1px solid var(--hairline);background:var(--surface);color:var(--muted);font-family:inherit;"
    "font-size:14px;font-weight:600;letter-spacing:-.224px;cursor:pointer}"
    ".a-pill.on{border-color:var(--blue);background:var(--blue-tint);color:var(--blue)}"
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/settings\" aria-label=\"返回设置\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">启用的温室</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<p class=\"a-intro\">只启用实际接了加热器的温室</p>"
    "<div class=\"a-card\" id=\"list\"></div>"\
    "<div class=\"a-err\" id=\"zerr\"></div>"
    "<p class=\"a-foot\">点一下按钮就生效：停用的温室会立刻断电，"
    "实时数据、屏幕轮播和云端上报都不再显示它。全部停用时，整机不加热。</p>"
    "</div></div>"
    "<script>" JS_HELPERS
    "var zones=[];"
    "function render(){var h='';"
    "zones.forEach(function(z,i){"
    "h+='<div class=\"a-zrow\"><div class=\"a-zn\">'+esc(z.name)+'</div>'+"
    "'<button class=\"a-pill'+(z.en?' on':'')+'\" onclick=\"tog('+i+')\">'+"
    "(z.en?'已启用':'未启用')+'</button></div>';});"
    "document.getElementById('list').innerHTML=h;}"
    /* 状态以用户这次点出来的为准，先本地翻转再整体提交掩码 */
    "function zerr(t){document.getElementById('zerr').textContent=t;}"\
    "function tog(i){zones[i].en=!zones[i].en;var m=0;"
    "zones.forEach(function(z,j){if(z.en)m|=(1<<j);});"
    "post('/api/zones',{mask:m})"
    ".then(function(d){if(!d.ok)zerr(d.msg||'保存失败');else zerr('');load();})"
    ".catch(function(){zerr('请求超时，请重试');load();});}"
    "function load(){api('/api/status').then(function(d){zones=d.zones;render();});}"
    "load();"
    "</script></body></html>";

/* -------------------------- 模式回差页 -------------------------- */

/**
 * GET /hyst ——「模式回差」页：设置三个可加热模式的回差。
 *
 * 回差 = 起始加热阈值相对目标温度的落后量：目标 27℃、回差 1℃
 * 就是在低于 26℃ 时才加热，加热到 27℃ 断开。
 */
static const char *PAGE_HYST_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>模式回差 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/settings\" aria-label=\"返回设置\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">模式回差</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<p class=\"a-intro\">各模式低于「目标 − 回差」才开始加热</p>"
    "<div class=\"a-card\">"
    "<div class=\"a-mrow\">"
    "<div class=\"a-tx\"><b>自动模式</b><span>回差大一点更稳、更省电</span></div>"
    "<button class=\"a-stepbtn\" onclick=\"hstep(0,-0.1)\">−</button>"
    "<span class=\"a-val\" id=\"h0\">--</span>"
    "<button class=\"a-stepbtn\" onclick=\"hstep(0,0.1)\">+</button>"
    "</div>"
    "<div class=\"a-mrow\">"
    "<div class=\"a-tx\"><b>制热模式</b><span>回差小一点更贴近目标温度</span></div>"
    "<button class=\"a-stepbtn\" onclick=\"hstep(3,-0.1)\">−</button>"
    "<span class=\"a-val\" id=\"h3\">--</span>"
    "<button class=\"a-stepbtn\" onclick=\"hstep(3,0.1)\">+</button>"
    "</div>"
    "<div class=\"a-mrow\">"
    "<div class=\"a-tx\"><b>节能模式</b><span>回差越大越省电</span></div>"
    "<button class=\"a-stepbtn\" onclick=\"hstep(5,-0.1)\">−</button>"
    "<span class=\"a-val\" id=\"h5\">--</span>"
    "<button class=\"a-stepbtn\" onclick=\"hstep(5,0.1)\">+</button>"
    "</div>"
    "</div>"
    "<p class=\"a-foot\">回差范围 0~10℃，精度 0.1℃。加热到目标温度就会停止，"
    "掉到「目标 − 回差」才重新开始。设置立即生效并保存。</p>"
    "</div></div>"
    "<script>" JS_HELPERS
    "var hy={0:1.0,3:0.5,5:2.0};"
    "function hsv(m,v){if(typeof v!=='number')v=hy[m];"
    "hy[m]=v;document.getElementById('h'+m).textContent=v.toFixed(1)+'℃';}"
    "function hstep(m,d){var v=Math.round((hy[m]+d)*10)/10;"
    "if(v<0)v=0;if(v>10)v=10;"
    "post('/api/hyst',{mode:m,value:v}).then(load);}"
    "function load(){api('/api/status').then(function(d){"
    "hsv(0,d.hystAuto);hsv(3,d.hystHeat);hsv(5,d.hystEco);});}"
    "load();"
    "</script></body></html>";

/* -------------------------- 继电器调试页 -------------------------- */

/* 调试页：每个温室三个按钮（自动 / 开 / 关）。
   「自动」把该路交回温控逻辑；「开」「关」强制驱动该路继电器。
   手动接管不写 NVS，设备重启后自动回到温控逻辑。 */
static const char *PAGE_DEBUG_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>继电器调试 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    ".a-drow{padding:16px 20px;border-bottom:1px solid var(--divider)}"
    ".a-drow:last-child{border-bottom:0}"
    ".a-dhead{display:flex;align-items:baseline;gap:10px;margin-bottom:12px}"
    ".a-dhead b{font-size:17px;font-weight:600;letter-spacing:-.374px}"
    ".a-dhead .a-dt{font-size:14px;color:var(--muted);letter-spacing:-.224px}"
    ".a-drow .a-tag{margin-left:auto}"
    ".a-doff{font-size:14px;color:var(--muted);letter-spacing:-.224px;line-height:1.7}"
    /* 进入调试前的挡板 */
    ".a-mask{position:fixed;left:0;top:0;right:0;bottom:0;z-index:99;"
    "background:var(--scrim);display:flex;align-items:center;"
    "justify-content:center;padding:24px}"
    ".a-mask .a-bx{width:100%;max-width:360px;background:var(--surface);"
    "border:1px solid var(--hairline);border-radius:var(--r-lg);padding:24px 22px;text-align:center}"
    ".a-mask h2{font-size:17px;font-weight:600;letter-spacing:-.374px;margin:0 0 8px}"
    ".a-mask p{margin:0 0 20px;font-size:14px;color:var(--muted);line-height:1.6}"
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/settings\" aria-label=\"返回设置\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">继电器调试</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-warn\">这是调试功能。手动接管期间该路不受温度判定、模式、"
    "整机总开关的控制，整机关机后仍会保持吸合。设备重启后自动恢复温控控制，不会保存。</div>"
    "<div class=\"a-card\"><div id=\"dbg\"></div></div>"
    "</div></div>"
    /* 进入调试前先挡一层：调试期间不能让温控逻辑也在动继电器 */
    "<div class=\"a-mask\" id=\"msk\"><div class=\"a-bx\">"
    "<h2>进入继电器调试</h2>"
    "<p>接下来要手动操作继电器的通断。为避免温控逻辑同时改变继电器状态，"
    "按下确定后会关闭整机温控（若本来就是关闭的则不做处理）。</p>"
    "<button class=\"a-btn\" id=\"mskok\" style=\"width:100%\">确定</button>"
    "</div></div><script>" JS_HELPERS
    /* zone 从 1 开始（跟页面上的「温室N」一致），后端接口也是 1~6 */
    "function act(i,s){post('/api/relay',{zone:(i+1),state:s}).then(load);}"
    "function row(i,z){"
    /* 未启用的温室不给操作按钮：点了也会被后端拒绝，不如直接说清楚 */
    "if(!z.en)return '<div class=\"a-drow\"><div class=\"a-dhead\"><b>'+esc(z.name)+'</b>'"
    "+'<span class=\"a-tag mute\">未启用</span></div>'"
    "+'<div class=\"a-doff\">"
    "该温室未启用，不参与加热。要调试请先到「设置 → 启用的温室」启用它。</div></div>';"
    "var m=z.manual||0;"
    "var on=(m===1)||(m===0&&z.hot);"
    "var tag=m===0?'':(m===1?',手动开':',手动关');"
    "return '<div class=\"a-drow\"><div class=\"a-dhead\"><b>'+esc(z.name)+'</b>'"
    "+'<span class=\"a-dt\">'+(z.temp<-50?'--':z.temp.toFixed(1)+'℃')+'</span>'"
    "+'<span class=\"a-tag'+(z.hot?' warm':'')+'\">'+(z.hot?'继电器吸合':'继电器断开')+tag+'</span></div>'"
    "+'<div class=\"a-btn '+(on?'':'outline')+'\" style=\"width:100%\" onclick=\"act('+i+','+(on?2:1)+')\">'+"
    "(on?'已开启，点此关闭':'已关闭，点此开启')+'</div></div>';}"
    "function load(){api('/api/status').then(function(d){"
    "var h='';d.zones.forEach(function(z,i){h+=row(i,z);});"
    "document.getElementById('dbg').innerHTML=h;});}"
    /* 确定后才开始轮询：挡板没点掉，页面不会动继电器 */
    "function begin(){document.getElementById('msk').style.display='none';"
    "load();setInterval(load,3000);}"
    "document.getElementById('mskok').onclick=function(){"
    "var b=this;b.disabled=true;"
    "api('/api/status').then(function(d){"
    "if(d.power){return post('/api/power',{on:0});}return null;"
    "}).then(begin,function(){b.disabled=false;});};"
    "</script></body></html>";

/* -------------------------- 定时设置页 -------------------------- */

/* 定时设置页。语义与云端 App 的「定时设置」一致：
   到点把整机温控打开或关闭，重复方式为每天或指定星期。
   设备时间来自 SNTP（北京时间），没对上时页面会提示。 */
static const char *PAGE_TIMER_HTML =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>定时设置 - multi_zone_thermo</title><style>" CSS_APPLE CSS_APPLE_SUB
    /* 定时列表行 */
    ".a-trow{display:flex;align-items:center;gap:10px;padding:16px 20px;"
    "border-bottom:1px solid var(--divider)}"
    ".a-trow:last-child{border-bottom:0}"
    ".a-trow .a-info{flex:1;min-width:0}"
    ".a-trow .a-info b{display:block;font-size:17px;font-weight:600;letter-spacing:-.374px}"
    ".a-trow .a-info span{display:block;font-size:14px;color:var(--muted);margin-top:2px;"
    "letter-spacing:-.224px}"
    ".a-trow.off .a-info b{color:var(--ink-faint)}"
    ".a-del{flex:none;background:transparent;border:0;color:var(--bad);font-family:inherit;"
    "font-size:14px;font-weight:600;letter-spacing:-.224px;padding:8px 12px;min-height:36px;"
    "cursor:pointer}"
    /* 星期药丸 */
    ".a-days{display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}"
    ".a-days button{border:1px solid var(--hairline);background:var(--surface);"
    "border-radius:var(--r-pill);padding:0 16px;min-height:36px;font-family:inherit;"
    "font-size:14px;font-weight:600;letter-spacing:-.224px;color:var(--ink-80);cursor:pointer}"
    ".a-days button.on{border-color:var(--blue);background:var(--blue-tint);color:var(--blue)}"
    /* 时间选择：底部弹出的滚轮面板 */
    ".a-ttg{padding:14px 8px;border:1px solid var(--hairline);border-radius:var(--r-md);"
    "background:var(--surface);text-align:center;font-size:17px;color:var(--blue);cursor:pointer}"
    ".a-pwheel{position:relative;display:flex;gap:6px;height:200px;background:var(--pearl);"
    "border-radius:var(--r-md);overflow:hidden}"
    /* 上下淡出遮罩：功能性遮罩，不是装饰渐变 */
    ".a-pwheel:before,.a-pwheel:after{content:'';position:absolute;left:0;right:0;height:70px;"
    "pointer-events:none;z-index:2}"
    ".a-pwheel:before{top:0;background:linear-gradient(var(--pearl),transparent)}"
    ".a-pwheel:after{bottom:0;background:linear-gradient(transparent,var(--pearl))}"
    ".a-col{flex:1;overflow-y:scroll;scroll-snap-type:y mandatory;height:100%;"
    "-webkit-overflow-scrolling:touch;scrollbar-width:none;padding:80px 0}"
    ".a-col::-webkit-scrollbar{display:none}"
    ".a-item{height:40px;line-height:40px;text-align:center;scroll-snap-align:center;"
    "font-size:17px;color:var(--muted)}"
    ".a-mid{position:absolute;top:50%;left:6px;right:6px;height:40px;transform:translateY(-50%);"
    "border-top:1px solid var(--chip);border-bottom:1px solid var(--chip);pointer-events:none;z-index:1}"
    ".a-tpmask{position:fixed;inset:0;background:var(--scrim-soft);display:none;align-items:flex-end;z-index:100}"
    ".a-tpmask.show{display:flex}"
    ".a-tppanel{width:100%;max-width:480px;background:var(--surface);border-radius:18px 18px 0 0;"
    "padding-bottom:env(safe-area-inset-bottom)}"
    ".a-tpbar{display:flex;align-items:center;justify-content:space-between;padding:12px 16px;"
    "border-bottom:1px solid var(--divider)}"
    ".a-tpbar b{font-size:17px;font-weight:600;letter-spacing:-.374px}"
    ".a-tpbar button{background:none;border:0;font-family:inherit;font-size:17px;color:var(--blue);"
    "padding:6px 10px;cursor:pointer}"
    "</style></head><body>"
    "<nav class=\"a-nav\"><div class=\"a-inner\">"
    "<a class=\"a-brand\" href=\"/\">multi_zone_thermo</a>"
    "</div></nav>"
    "<div class=\"a-subnav\"><div class=\"a-inner\">"
    "<a class=\"a-back\" href=\"/?tab=c\" aria-label=\"返回主面板\">" SVG_ARROWLEFT "</a>"
    "<span class=\"a-title\">定时设置</span>"
    "</div></div>"
    "<div class=\"a-wrap\"><div class=\"a-stack\">"
    "<div class=\"a-card\"><div class=\"a-trow\">"
    "<div class=\"a-info\"><b id=\"ctime\">--</b><span id=\"cstate\">正在读取设备时间…</span></div>"
    "</div></div>"
    "<div class=\"a-card\">"
    "<div class=\"a-sect\">已添加的定时</div>"
    "<div id=\"tl\"><div class=\"a-empty\">还没有定时任务</div></div></div>"
    "<div class=\"a-card\">"
    "<div class=\"a-sect\">选择定时内容</div>"
    "<div style=\"padding:0 20px 18px\"><div class=\"a-seg\">"
    "<button id=\"bon\" class=\"on\" onclick=\"pact(1)\">打开设备</button>"
    "<button id=\"boff\" onclick=\"pact(0)\">关闭设备</button></div></div>"
    "<div class=\"a-sect\">重复设置</div>"
    "<div style=\"padding:0 20px 18px\"><div class=\"a-seg\">"
    "<button id=\"bdaily\" class=\"on\" onclick=\"dset(1)\">每天</button>"
    "<button id=\"bweek\" onclick=\"dset(0)\">自定义</button></div>"
    "<div class=\"a-days\" id=\"wd\"></div></div>"
    "<div class=\"a-sect\">选择时间</div>"
    "<div style=\"padding:0 20px 18px\">"
    "<div class=\"a-ttg\" id=\"ttg\" onclick=\"openTP()\">点击选择时间</div>"
    "<p class=\"a-intro\" style=\"margin:12px 0 0\">点击选择时分秒。设备时间以网络校时为准（北京时间），校时之前定时不会执行。</p></div>"
    "<div style=\"padding:0 20px 20px\">"
    "<button class=\"a-btn\" style=\"width:100%\" onclick=\"add(this)\">添加定时</button>"\
    "<div class=\"a-err\" id=\"tmerr\"></div></div>"
    "</div>"
    "</div></div>"
    "<div class=\"a-tpmask\" id=\"tpmask\" onclick=\"closeTP(event)\">"
    "<div class=\"a-tppanel\">"
    "<div class=\"a-tpbar\"><button onclick=\"closeTP()\">取消</button>"
    "<b>选择时间</b>"
    "<button onclick=\"okTP()\">确定</button></div>"
    "<div class=\"a-pwheel\"><div class=\"a-mid\"></div>"
    "<div class=\"a-col\" id=\"ch\"></div>"
    "<div class=\"a-col\" id=\"cm\"></div>"
    "<div class=\"a-col\" id=\"cs\"></div></div>"
    "</div></div>"
    "<script>" JS_HELPERS
    /* 星期位掩码：bit0=周日 … bit6=周六，与 scheduler 组件一致 */
    "var WD=[{n:'周一',b:2},{n:'周二',b:4},{n:'周三',b:8},{n:'周四',b:16},"
    "{n:'周五',b:32},{n:'周六',b:64},{n:'周日',b:1}];"
    "var DAILY=127,actv=1,dmode=1,dmask=0,busy=0,dev={valid:false,time:''},"
    "curH=0,curM=0,curS=0,tpChosen=0;"
    "function pad(n){return (n<10?'0':'')+n;}"
    /* 当前时刻：优先取设备校时后的北京时间（定时以设备时钟为准），
       设备还没校时退回浏览器本地时间 */
    "function curHMS(){var p,d;"
    "if(dev&&dev.valid&&dev.time){p=dev.time.split(' ')[1].split(':');"
    "return [parseInt(p[0],10),parseInt(p[1],10),parseInt(p[2],10)];}"
    "d=new Date();return [d.getHours(),d.getMinutes(),d.getSeconds()];}"
    /* 时间盒：没选过就显示引导文案，选过才显示时分秒 */
    "function showHMS(){document.getElementById('ttg').textContent=tpChosen?"
    "pad(curH)+':'+pad(curM)+':'+pad(curS):'点击选择时间';}"
    /* 加/删定时要等设备发 HTTPS 去改云端，一次 5 秒上下。
       点下去先把按钮置灰改成「xx中…」，让用户知道在干活；
       busy 期间跳过 5 秒一次的自动刷新，否则按钮会被重新渲染冲掉。 */
    "function lock(el,txt){busy=1;if(el){"
    "if(el.getAttribute('data-orig')===null)el.setAttribute('data-orig',el.textContent);"
    "el.disabled=true;el.textContent=txt;}}"
    /* 解锁：把按钮恢复成原来的文字并可点。fixed 位置的按钮
       （如「添加定时」）不会随列表重渲染重建，不解锁就一直卡在「添加中…」 */
    "function unlock(el){busy=0;if(el){el.disabled=false;"
    "var o=el.getAttribute('data-orig');if(o!==null)el.textContent=o;}}"
    "function tmerr(t){document.getElementById('tmerr').textContent=t;}"\
    "function fail(btn){unlock(btn);tmerr('请求超时，请重试');load();}"
    "function done(d,msg,btn){unlock(btn);if(!d.ok)tmerr(d.msg||msg);else tmerr('');load();}"
    /* 填一列滚轮：n 个补零项 */
    "function fillCol(id,n){var el=document.getElementById(id),i,h='';"
    "for(i=0;i<n;i++){h+='<div class=\"a-item\">'+pad(i)+'</div>';}"
    "el.innerHTML=h;}"
    /* 读一列滚轮当前停在哪一项：snap 后 scrollTop 是 40 的倍数 */
    "function pval(id){var el=document.getElementById(id);return Math.round(el.scrollTop/40);}"
    /* 点时间盒：弹出滚轮，滚轮停在当前时间；没选过就一直停在当前时间 */
    "function openTP(){var t=curHMS();"
    "document.getElementById('tpmask').className='a-tpmask show';"
    "document.getElementById('ch').scrollTop=t[0]*40;"
    "document.getElementById('cm').scrollTop=t[1]*40;"
    "document.getElementById('cs').scrollTop=t[2]*40;}"
    /* 确定：读三列的值，更新显示并关闭 */
    "function okTP(){curH=pval('ch');curM=pval('cm');curS=pval('cs');tpChosen=1;showHMS();"
    "document.getElementById('tpmask').className='a-tpmask';}"
    /* 取消：关闭。点遮罩空白处才关，点面板内不关 */
    "function closeTP(e){if(e&&e.target.id!=='tpmask')return;"
    "document.getElementById('tpmask').className='a-tpmask';}"
    "function init(){fillCol('ch',24);fillCol('cm',60);fillCol('cs',60);showHMS();"
    "var wd=document.getElementById('wd');"
    "WD.forEach(function(w){var b=document.createElement('button');"
    "b.textContent=w.n;b.onclick=function(){dmask^=w.b;this.className=dmask&w.b?'on':'';};"
    "wd.appendChild(b);});dset(1);}"
    "function pact(v){actv=v;"
    "document.getElementById('bon').className=v?'on':'';"
    "document.getElementById('boff').className=v?'':'on';}"
    "function dset(v){dmode=v;"
    "document.getElementById('bdaily').className=v?'on':'';"
    "document.getElementById('bweek').className=v?'':'on';"
    "document.getElementById('wd').style.display=v?'none':'flex';}"
    /* 每周重复时，掩码取用户勾选的星期；每天则固定全选 */
    "function daysVal(){return dmode?DAILY:dmask;}"
    "function dtext(d){if(d===DAILY)return '每天';"
    "var s='';WD.forEach(function(w){if(d&w.b)s+=w.n+' ';});return s||'（未选星期）';}"
    "function rowt(t){"
    "var on=!!t.on;"
    "return '<div class=\"a-trow'+(t.en?'':' off')+'\"><div class=\"a-info\"><b>'+"
    "pad(t.h)+':'+pad(t.m)+':'+pad(t.s)+'</b><span>'+"
    "(on?'打开设备':'关闭设备')+'，'+dtext(t.days)+(t.cloud?'':'，未同步')+'</span></div>'"
    "+'<button class=\"a-btn sm '+(t.en?'ghost':'outline')+'\" onclick=\"tog(this,'+t.i+','+(t.en?0:1)+')\">'+"
    "(t.en?'已启用':'已停用')+'</button>'"
    "+'<button class=\"a-del\" onclick=\"del(this,'+t.i+')\">删除</button></div>';}"
    "function load(){if(busy)return;api('/api/timer').then(function(d){"
    "dev=d;"
    "document.getElementById('ctime').textContent=d.valid?d.time:'尚未校时';"
    "document.getElementById('cstate').textContent=d.valid?"
    "'设备时间（北京时间），已联网校时':'设备还没有网络时间，联网后自动校时，定时暂不执行';"
    "var h='';(d.tasks||[]).forEach(function(t){h+=rowt(t);});"
    "if(!h)h='<div class=\"a-empty\">还没有定时任务</div>';"
    "document.getElementById('tl').innerHTML=h;});}"
    /* 添加一条定时 */
    "function add(b){"
    "var days=daysVal();"
    "if(!days){tmerr('请至少选择一个星期');return;}"
    /* 没选过时间就按当前时间加，与滚轮默认位置一致 */
    "if(!tpChosen){var t=curHMS();curH=t[0];curM=t[1];curS=t[2];}"
    "lock(b,'添加中…');"
    "post('/api/timer/add',{on:actv,hour:curH,min:curM,sec:curS,days:days})"
    ".then(function(d){done(d,'添加失败',b);}).catch(function(){fail(b);});}"
    "function del(b,i){lock(b,'删除中…');post('/api/timer/del',{index:i})"
    ".then(function(d){done(d,'删除失败',b);}).catch(function(){fail(b);});}"
    "function tog(b,i,en){lock(b,'处理中…');post('/api/timer/toggle',{index:i,en:en})"
    ".then(function(d){done(d,'操作失败',b);}).catch(function(){fail(b);});}"
    "init();load();setInterval(load,5000);"
    "</script></body></html>";

/**
 * URL 解码：%XX → 字符，+ → 空格。
 *
 * 前端用 encodeURIComponent 提交，密码里的特殊字符必须解码，否则密码错误。
 */
static void url_decode(char *dst, size_t dst_size, const char *src)
{
    size_t o = 0;
    while (*src != '\0' && o + 1 < dst_size) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            char hex[3] = { src[1], src[2], '\0' };
            dst[o++] = (char)strtol(hex, NULL, 16);
            src += 3;
        } else if (*src == '+') {
            dst[o++] = ' ';
            src++;
        } else {
            dst[o++] = *src++;
        }
    }
    dst[o] = '\0';
}

/**
 * 从 urlencoded 串里取出某个参数的值（已 URL 解码）。
 *
 * 找不到参数时返回 false，out 保持不变。
 */
static bool form_get(const char *buf, const char *key, char *out, size_t out_size)
{
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "%s=", key);

    const char *p = strstr(buf, pattern);
    if (p == NULL) {
        return false;
    }
    p += strlen(pattern);

    size_t n = strcspn(p, "&");
    if (n >= out_size) {
        n = out_size - 1;
    }
    char raw[160];
    memcpy(raw, p, n);
    raw[n] = '\0';

    url_decode(out, out_size, raw);
    return true;
}

/* ------------------------------------------------------------------ */
/* 路由处理                                                            */
/* ------------------------------------------------------------------ */

/**
 * 记录一个请求：路径 + 来源页。
 *
 * 网页交互出问题时（「点了没反应」「莫名其妙被关掉」），服务端唯一的线索就是
 * 收到了什么请求、从哪个页面发来的。httpd 自带的请求日志是 DEBUG 级，
 * 而本项目的日志上限是 INFO，打不出来，所以自己记。
 */
static void log_req(httpd_req_t *req)
{
    char ref[64] = "";
    httpd_req_get_hdr_value_str(req, "Referer", ref, sizeof(ref));
    /* req->uri 里已经带着 query 串，不用再取一次 */
    ESP_LOGI(TAG, "请求 %s（来自 %s）", req->uri, ref[0] ? ref : "未知");
}

/**
 * 把页面里的两处字面量换成运行时值，一次扫描完成：
 *
 *   "multi_zone_thermo" → 品牌名 + "_" + 设备编号（左上角 a-brand 与 <title>）
 *   "multi-zone-thermo" → 实际配网热点名（配网页里写死的旧名字会让用户连错）
 *
 * 页面是编译期常量，设备编号是运行时才有的，所以只能在这里替换。
 * 两个来源串在页面里都没有别的用途（只出现在 a-brand / <title> 与配网页文案里），
 * 全量替换是安全的。
 *
 * @return 新缓冲（malloc，调用方 free）；内存不足返回 NULL
 */
static char *expand_page(const char *page)
{
    char brand[48];
    char ssid[32];
    snprintf(brand, sizeof(brand), "multi_zone_thermo%s%s",
             device_id_is_set() ? "_" : "", device_id_get());
    device_id_build_ssid(ssid, sizeof(ssid));

    const char *from[2] = { "multi_zone_thermo", "multi-zone-thermo" };
    const char *to[2]   = { brand, ssid };
    const size_t from_len[2] = { strlen(from[0]), strlen(from[1]) };

    /* 第一遍只量长度，第二遍才写：省掉反复 realloc */
    size_t out_len = 0;
    for (const char *p = page; *p != '\0'; ) {
        int hit = -1;
        for (int i = 0; i < 2; i++) {
            if (strncmp(p, from[i], from_len[i]) == 0) {
                hit = i;
                break;
            }
        }
        if (hit >= 0) {
            out_len += strlen(to[hit]);
            p += from_len[hit];
        } else {
            out_len++;
            p++;
        }
    }

    char *out = malloc(out_len + 1);
    if (out == NULL) {
        return NULL;
    }

    char *w = out;
    for (const char *p = page; *p != '\0'; ) {
        int hit = -1;
        for (int i = 0; i < 2; i++) {
            if (strncmp(p, from[i], from_len[i]) == 0) {
                hit = i;
                break;
            }
        }
        if (hit >= 0) {
            size_t n = strlen(to[hit]);
            memcpy(w, to[hit], n);
            w += n;
            p += from_len[hit];
        } else {
            *w++ = *p++;
        }
    }
    *w = '\0';
    return out;
}

/**
 * 发送一个 HTML 页面。
 *
 * 必须带 no-store：固件一更新，浏览器手里还留着旧 HTML，
 * 点按钮时执行的还是旧脚本（表现为「点了没反应」「跳到旧页面」）。
 * 这类问题极难从代码上查出来 —— 页面是浏览器缓存的，服务端根本不知道。
 *
 * 先把页面里的品牌名与热点名换成带设备编号的实际值（见 expand_page），
 * 再在末尾注入长按 BOOT 键的确认框，这样任何页面都能弹出来，
 * 包括忘了密码时正停着的登录页。注入失败就发原页面 —— 总比不响应强。
 */
static esp_err_t send_page(httpd_req_t *req, const char *page)
{
    char *expanded = expand_page(page);
    if (expanded == NULL) {
        ESP_LOGW(TAG, "替换设备编号时内存不足，页面里显示的是不带编号的名字");
    }
    const char *src = expanded ? expanded : page;

    const char *body_end = "</body>";
    const char *at = strstr(src, body_end);
    size_t head_len = at ? (size_t)(at - src) : strlen(src);
    size_t tail_len = at ? strlen(body_end) : 0;
    size_t inject_len = strlen(HTML_FACTORY_RESET);

    char *html = malloc(head_len + inject_len + tail_len + 1);
    if (html == NULL) {
        ESP_LOGW(TAG, "注入确认框时内存不足，发原页面");
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
        httpd_resp_sendstr(req, src);
        free(expanded);
        return ESP_OK;
    }

    memcpy(html, src, head_len);
    memcpy(html + head_len, HTML_FACTORY_RESET, inject_len);
    memcpy(html + head_len + inject_len, src + head_len, tail_len);
    html[head_len + inject_len + tail_len] = '\0';
    free(expanded);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    httpd_resp_send(req, html, head_len + inject_len + tail_len);
    free(html);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 登录门禁                                                            */
/* ------------------------------------------------------------------ */

/**
 * 判断某个路径当前是否免登录。
 *
 * 登录页、退出、鉴权状态查询永远放行 —— 否则未登录访问首页会自己跳自己。
 * 配网模式（设备自己在开热点）下额外放行配网页与热点扫描：
 * 这时候连上热点的多半是正在配网的人，但也可能是邻居，
 * 不能让他们顺带拿到设备密钥或吸合继电器。
 *
 * 本地模式例外：用户明确选了「就在本地用」，但热点仍是开放网络，
 * 所以控制设备必须登录 —— 这正是本地模式存在的意义（本地也能控温）。
 */
static bool path_is_public(const char *uri)
{
    if (strcmp(uri, "/login") == 0 ||
        strcmp(uri, "/logout") == 0 ||
        strcmp(uri, "/api/auth") == 0 ||
        /* 恢复出厂的确认框必须出现在未登录的登录页上 ——
           忘了密码的人正停在那一页。安全性靠「只有物理长按 BOOT 才能触发」，
           不靠登录。 */
        strcmp(uri, "/api/factory-reset") == 0) {
        return true;
    }

    /* 本地模式：什么都得登录（登录页本身在上面已放行） */
    if (wifi_prov_is_local_mode()) {
        return false;
    }

    if (!wifi_prov_is_provisioning()) {
        return false;
    }

    /* 配网模式：只放行配网页、热点扫描与状态查询 */
    if (strcmp(uri, "/") == 0 ||
        strcmp(uri, "/wifi-setup") == 0 ||
        strcmp(uri, "/setup") == 0 ||
        strcmp(uri, "/wifi") == 0 ||
        strcmp(uri, "/api/scan") == 0 ||
        strcmp(uri, "/api/status") == 0) {
        return true;
    }

    return false;
}

/**
 * 门禁：未登录就拦下来。
 *
 * 页面跳登录页，接口回 401（前端据此跳登录页）。
 *
 * @return true 表示已登录，可以继续处理
 */
static bool require_login(httpd_req_t *req)
{
    if (path_is_public(req->uri)) {
        return true;
    }
    if (web_auth_check(req)) {
        return true;
    }

    if (strncmp(req->uri, "/api/", 5) == 0) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"unauthorized\",\"msg\":\"请先登录\"}");
    } else {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/login");
        httpd_resp_send(req, NULL, 0);
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* POST 请求体解析                                                      */
/* ------------------------------------------------------------------ */

/**
 * 读一次 POST 请求体。
 *
 * 缓冲从堆上分配：httpd 每个连接一个任务，静态缓冲会被并发写坏。
 *
 * @param req     请求
 * @param max_len 字节上限；请求体不小于它就拒绝
 * @return malloc 出来的请求体串（调用者负责 free）；失败返回 NULL
 */
static char *body_read_n(httpd_req_t *req, size_t max_len)
{
    int len = req->content_len;
    if (len <= 0 || (size_t)len >= max_len) {
        return NULL;
    }

    char *buf = malloc((size_t)len + 1);
    if (buf == NULL) {
        return NULL;
    }

    /* 循环读满：body 比一次 recv 的量长时，只读一次会拿到半截 */
    int got = 0;
    while (got < len) {
        int ret = httpd_req_recv(req, buf + got, (size_t)(len - got));
        if (ret <= 0) {
            free(buf);
            return NULL;
        }
        got += ret;
    }
    buf[got] = '\0';
    return buf;
}

/**
 * 读一次 POST 请求体（表单用，上限 HTTP_MAX_REQ_LEN）。
 *
 * 缓冲从堆上分配：httpd 每个连接一个任务，静态缓冲会被并发写坏。
 *
 * @param req 请求
 * @return malloc 出来的请求体串（调用者负责 free）；失败返回 NULL
 */
static char *body_read(httpd_req_t *req)
{
    return body_read_n(req, HTTP_MAX_REQ_LEN);
}

/**
 * 从 urlencoded 请求体里精确取一个参数的值（已 URL 解码）。
 *
 * 按 '&' 分段后逐段比对参数名，不能用 strstr 找子串 ——
 * 找 "on=" 会命中 "days=" 里的 "on="，取到错的值。
 *
 * @return true 表示找到了
 */
static bool body_get(const char *body, const char *key, char *out, size_t out_size)
{
    size_t klen = strlen(key);
    const char *p = body;

    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);

        if (seg > klen && p[klen] == '=' && strncmp(p, key, klen) == 0) {
            /* 先截出这一段再解码 —— 直接把 p 交给 url_decode
               会把后面的参数（&xxx=yyy）一起吃进来 */
            char raw[192];
            size_t n = seg - klen - 1;
            if (n >= sizeof(raw)) {
                n = sizeof(raw) - 1;
            }
            memcpy(raw, p + klen + 1, n);
            raw[n] = '\0';
            url_decode(out, out_size, raw);
            return true;
        }

        if (amp == NULL) {
            break;
        }
        p = amp + 1;
    }
    return false;
}

/**
 * 取请求体里的一个数值参数。
 *
 * @param body 请求体
 * @param key  参数名
 * @param def  参数缺失时的默认值
 */
static float body_float(const char *body, const char *key, float def)
{
    char v[64];

    if (!body_get(body, key, v, sizeof(v)) || v[0] == '\0') {
        return def;
    }
    return (float)atof(v);
}

/**
 * 取请求体里的一个整数参数。
 */
static int body_int(const char *body, const char *key, int def)
{
    char v[64];

    if (!body_get(body, key, v, sizeof(v)) || v[0] == '\0') {
        return def;
    }
    return atoi(v);
}

/**
 * GET / —— 按当前状态返回配网页、连接中页、成功页或主面板。
 */
static esp_err_t root_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    /* 本地模式：用户已经登录，直接给主面板 ——
       这就是「不联网也能控温」的入口。 */
    if (wifi_prov_is_local_mode()) {
        return send_page(req, PAGE_DASHBOARD_HTML);
    }
    /* 配网模式下：提交凭据后或切回联网后处于「连接中」，
       给连接中页让用户看到进度；否则给配网页。 */
    if (wifi_prov_is_provisioning()) {
        if (current_page() == PAGE_CONNECTING) {
            return send_page(req, PAGE_CONNECTING_HTML);
        }
        return send_page(req, PAGE_PROVISION_HTML);
    }

    const char *page;
    switch (current_page()) {
    case PAGE_CONNECTING: page = PAGE_CONNECTING_HTML; break;
    case PAGE_SUCCESS:    page = PAGE_SUCCESS_HTML;    break;
    case PAGE_DASHBOARD:  page = PAGE_DASHBOARD_HTML;  break;
    default:              page = PAGE_PROVISION_HTML;  break;
    }
    return send_page(req, page);
}

/**
 * GET /settings —— 齿轮按钮进来的设置页，列出各功能入口。
 */
static esp_err_t settings_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_SETTINGS_HTML);
}

/**
 * GET /debug —— 继电器调试页：手动开关每个温室的加热继电器。
 */
static esp_err_t debug_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_DEBUG_HTML);
}

/**
 * GET /zones ——「启用的温室」页：勾选实际接了加热器的温室。
 */
static esp_err_t zones_page_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_ZONES_HTML);
}

/**
 * GET /hyst ——「模式回差」页。
 */
static esp_err_t hyst_page_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_HYST_HTML);
}

/**
 * GET /aliyun ——「阿里云接入」页：填写设备三元组。
 */
static esp_err_t aliyun_page_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_ALIYUN_HTML);
}

/**
 * GET /api/aliyun —— 读取当前配置的阿里云三元组。
 *
 * 只回 ProductKey 与 DeviceName，**不回设备密钥**：
 * 密钥回显等于把一份能直接远程操控加热器的凭据送到任何打开这个页面的人眼前，
 * 哪怕这个页面有登录，它也会被顺手截图、被浏览器历史记住。
 * 页面上要改密钥就重新粘贴一次，留空表示沿用已保存的那份。
 */
static esp_err_t aliyun_api_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    aliyun_credentials_t cred;
    bool configured = (aliyun_credentials_load(&cred) == ESP_OK);

    /* 拼进 JSON 前先转义，否则密钥里带引号就能把响应结构弄坏 */
    char pk[ALIYUN_PK_MAX + 8] = { 0 };
    char dn[ALIYUN_DN_MAX + 8] = { 0 };
    json_escape(pk, sizeof(pk), configured ? cred.product_key : "");
    json_escape(dn, sizeof(dn), configured ? cred.device_name : "");

    char json[256];
    snprintf(json, sizeof(json),
             "{\"pk\":\"%s\",\"dn\":\"%s\",\"configured\":%s,\"ds_set\":%s}",
             pk, dn,
             configured ? "true" : "false",
             (configured && cred.device_secret[0] != '\0') ? "true" : "false");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 本地 OTA（固件升级）                                                */
/* ------------------------------------------------------------------ */

/** 一次从 socket 读多少字节。缓冲放堆上而不是栈上：httpd 任务栈只有 6KB */
#define OTA_CHUNK_SIZE        4096

/** 升级成功后等这么久再重启，让浏览器把响应收完 */
#define OTA_RESTART_DELAY_MS  1500

/**
 * 升级成功后延时重启。
 *
 * 不能在 handler 里直接 esp_restart()：响应还没发出去，浏览器会以为上传失败，
 * 而固件其实已经切好了 —— 用户会以为升级没成，再传一次。
 */
static void ota_restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(OTA_RESTART_DELAY_MS));
    ESP_LOGI(TAG, "新固件已就绪，重启");
    esp_restart();
}

/** 回一个 500 + JSON 错误，前端直接显示 msg */
static void ota_reply_error(httpd_req_t *req, const char *msg)
{
    char json[128];
    snprintf(json, sizeof(json), "{\"ok\":false,\"msg\":\"%s\"}", msg);
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
}

/**
 * GET /ota ——「固件升级」页。
 */
static esp_err_t ota_page_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_OTA_HTML);
}

/**
 * GET /api/ota —— 当前版本、正在跑哪个分区、下次升级写哪个分区。
 */
static esp_err_t ota_api_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);

    char json[320];
    snprintf(json, sizeof(json),
             "{\"version\":\"%s\",\"project\":\"%s\",\"idf\":\"%s\","
             "\"running\":\"%s\",\"next\":\"%s\",\"next_size\":%u}",
             app->version, app->project_name, app->idf_ver,
             running ? running->label : "?",
             next ? next->label : "",
             next ? (unsigned)next->size : 0u);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * POST /api/ota —— 接收一个 app 固件（.bin）并写进另一个 app 分区。
 *
 * 请求体就是固件本身（application/octet-stream），边收边写 flash，
 * 不整块读进内存 —— 固件 1.3MB，整块读进来会把内存吃光。
 *
 * 流程：esp_ota_begin（擦目标分区）→ 循环 recv + esp_ota_write →
 * esp_ota_end（校验镜像）→ esp_ota_set_boot_partition → 延时重启。
 *
 * 任何一步失败都**不改启动分区**，设备继续跑现在的固件：
 * 写一半断电、传错文件、校验不过，都只是这次升级作废，不会变砖。
 */
static esp_err_t ota_api_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    int total = req->content_len;
    if (total <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "空请求体");
        return ESP_OK;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        ESP_LOGE(TAG, "没有可用的升级分区（分区表里缺 ota_1？）");
        ota_reply_error(req, "没有可用的升级分区");
        return ESP_OK;
    }
    if ((size_t)total > target->size) {
        ESP_LOGE(TAG, "固件 %d 字节，超过升级分区 %u 字节", total, (unsigned)target->size);
        ota_reply_error(req, "固件比升级分区还大");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "开始 OTA：%d 字节 → 分区 %s（容量 %u 字节）",
             total, target->label, (unsigned)target->size);

    char *buf = malloc(OTA_CHUNK_SIZE);
    if (buf == NULL) {
        ota_reply_error(req, "内存不足");
        return ESP_OK;
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin 失败: %s", esp_err_to_name(err));
        free(buf);
        ota_reply_error(req, "升级分区擦除失败");
        return ESP_OK;
    }

    /* 擦 3MB 分区要几秒，这期间 flash 缓存被挂起、别的任务跑不动。
       任务看门狗是 10 秒，正常情况下够用；万一超时被重启，启动分区还没改，
       设备会继续跑旧固件 —— 升级作废但不变砖。 */
    int received = 0;
    while (received < total) {
        int want = total - received;
        if (want > OTA_CHUNK_SIZE) {
            want = OTA_CHUNK_SIZE;
        }

        int n = httpd_req_recv(req, buf, want);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;   /* 客户端只是慢，接着等 */
            }
            ESP_LOGE(TAG, "接收中断（已收 %d/%d 字节）", received, total);
            esp_ota_abort(handle);
            free(buf);
            ota_reply_error(req, "接收中断");
            return ESP_OK;
        }

        err = esp_ota_write(handle, buf, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write 失败: %s", esp_err_to_name(err));
            esp_ota_abort(handle);
            free(buf);
            ota_reply_error(req, "写入 flash 失败");
            return ESP_OK;
        }
        received += n;
    }
    free(buf);

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end 失败: %s", esp_err_to_name(err));
        ota_reply_error(req, "固件校验失败，不是有效的 app 固件");
        return ESP_OK;
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition 失败: %s", esp_err_to_name(err));
        ota_reply_error(req, "切换启动分区失败");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "OTA 完成：已写入 %d 字节，下次启动分区 = %s", total, target->label);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");

    xTaskCreate(ota_restart_task, "ota_restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

/**
 * POST /api/aliyun —— 保存阿里云三元组。
 *
 * 参数：pk（ProductKey）、dn（DeviceName）、ds（DeviceSecret）。
 * ds 留空表示沿用已保存的密钥，方便只改设备名而不用重新粘贴密钥。
 */
static esp_err_t aliyun_api_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char buf[HTTP_MAX_REQ_LEN] = { 0 };
    int len = req->content_len;
    if (len <= 0 || len >= HTTP_MAX_REQ_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体过大");
        return ESP_OK;
    }
    int ret = httpd_req_recv(req, buf, len);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "读取请求体失败");
        return ESP_OK;
    }
    buf[ret] = '\0';

    aliyun_credentials_t cred;
    memset(&cred, 0, sizeof(cred));

    if (!form_get(buf, "pk", cred.product_key, sizeof(cred.product_key)) ||
        !form_get(buf, "dn", cred.device_name, sizeof(cred.device_name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 pk 或 dn");
        return ESP_OK;
    }
    form_get(buf, "ds", cred.device_secret, sizeof(cred.device_secret));

    /* 密钥留空：沿用已保存的那一份 */
    if (cred.device_secret[0] == '\0') {
        aliyun_credentials_t old;
        if (aliyun_credentials_load(&old) == ESP_OK) {
            snprintf(cred.device_secret, sizeof(cred.device_secret), "%s", old.device_secret);
        }
    }

    if (!aliyun_credentials_valid(&cred)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "三元组不完整");
        return ESP_OK;
    }

    esp_err_t err = aliyun_credentials_save(&cred);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存阿里云三元组失败: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "保存失败");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "已保存阿里云三元组：%s/%s", cred.product_key, cred.device_name);

    /* 断开当前连接，下一次 ensure_connected() 会用新凭据重建 —— 不用重启设备 */
    aliyun_mqtt_reconnect();

    char json[64];
    snprintf(json, sizeof(json), "{\"ok\":true}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /wifi-setup —— 设置页的「WiFi 配置」入口：只负责换 WiFi，不问使用方式。
 *
 * 已联网时这个页面就是纯粹的 WiFi 列表 —— 使用方式在配网阶段就定过了，
 * 没必要再问一遍（前端按路径把「使用方式」那张卡藏掉）。
 *
 * 本地模式（不联网）例外：用户来这里就是为了切回联网，所以跳到 /setup ——
 * 那里带「使用方式」二选一。
 */
static esp_err_t wifi_setup_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    if (wifi_prov_is_local_mode()) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/setup");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    if (wifi_prov_is_connected()) {
        s_page = PAGE_PROVISION;
    }
    ESP_LOGI(TAG, "访问 %s", req->uri);
    return send_page(req, PAGE_PROVISION_HTML);
}

/**
 * GET /setup —— 带「使用方式」二选一的配网页。
 *
 * 首次配网（根路径）与本地模式下的「切回联网」都走这里。
 */
static esp_err_t setup_page_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    ESP_LOGI(TAG, "访问 %s", req->uri);
    return send_page(req, PAGE_PROVISION_HTML);
}

/**
 * GET /wifi-cancel —— 放弃切换网络，302 跳回设置页。
 *
 * 配网页是从设置页进来的，返回就回设置页；同时把页面状态切回主面板，
 * 这样再从设置页点「返回主面板」拿到的是仪表盘而不是配网页。
 */
static esp_err_t wifi_cancel_handler(httpd_req_t *req)
{
    if (!require_login(req)) {
        return ESP_OK;
    }
    if (wifi_prov_is_connected()) {
        s_page = PAGE_DASHBOARD;
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/settings");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/**
 * POST /wifi —— 接收 ssid / password 表单，转交 wifi_prov 去连接。
 *
 * 凭据只是「提交」，真正连不连得上由 wifi_prov 异步完成，
 * 这里先把页面切到连接中，成功与否由回调推进状态机。
 */
static esp_err_t wifi_post_handler(httpd_req_t *req)
{
    if (!require_login(req)) {
        return ESP_OK;
    }
    char buf[HTTP_MAX_REQ_LEN] = { 0 };
    int len = req->content_len;
    if (len <= 0 || len >= HTTP_MAX_REQ_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体过大");
        return ESP_OK;
    }
    int ret = httpd_req_recv(req, buf, len);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "读取请求体失败");
        return ESP_OK;
    }
    buf[ret] = '\0';

    /* 解析 application/x-www-form-urlencoded: ssid=xxx&password=yyy */
    char ssid[33] = { 0 };
    char password[64] = { 0 };

    if (!form_get(buf, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "缺少 ssid");
        return ESP_OK;
    }
    form_get(buf, "password", password, sizeof(password));

    ESP_LOGI(TAG, "收到配网请求，SSID=%s，密码长度=%d", ssid, (int)strlen(password));
    esp_err_t err = wifi_prov_submit_credentials(ssid, password);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "保存凭据失败");
        return ESP_OK;
    }

    s_page = PAGE_CONNECTING;

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

/**
 * GET /api/status —— 主面板轮询的 JSON 状态。
 *
 * 内容：页面状态、各路温度与加热状态、当前 SSID、连接/配网状态、
 * IP、MQTT 连接状态、整机目标温度、模式、整机开关、上次失败原因。
 */
static esp_err_t status_get_handler(httpd_req_t *req)
{
    if (!require_login(req)) {
        return ESP_OK;
    }
    char json[1024];
    char zones[512] = "";
    const char *ip = wifi_prov_get_ip();

    for (int i = 0; i < ZONE_COUNT; i++) {
        char one[96];
        char tname[16];
        const zone_ctrl_state_t *zstate = zone_ctrl_get(i);
        snprintf(tname, sizeof(tname), "温室%d", i + 1);
        char tesc[32];
        json_escape(tesc, sizeof(tesc), tname);
        /* manual：0 自动 / 1 强制开 / 2 强制关，调试页要显示接管状态
           en：该温室是否启用。数组照旧返回全部 6 条 —— 调试页要能操作每一路，
           主面板自己在渲染时按 en 过滤，不在后端裁剪拼好的 JSON 片段。 */
        snprintf(one, sizeof(one),
                 "%s{\"name\":\"%s\",\"temp\":%.1f,\"hot\":%s,\"manual\":%d,\"en\":%s}",
                 (i == 0) ? "" : ",", tesc, zstate->current,
                 zstate->heating ? "true" : "false",
                 (int)zone_ctrl_get_manual(i),
                 zone_ctrl_is_enabled(i) ? "true" : "false");
        strncat(zones, one, sizeof(zones) - strlen(zones) - 1);
    }

    char ssid_esc[64];
    char cur_ssid[33] = "";
    if (wifi_prov_is_connected()) {
        /* 取驱动里真实的 SSID，不自己缓存 —— 切换/回滚后缓存的值会过期 */
        wifi_config_t cfg = { 0 };
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
            snprintf(cur_ssid, sizeof(cur_ssid), "%s", (char *)cfg.sta.ssid);
        }
    }
    json_escape(ssid_esc, sizeof(ssid_esc), cur_ssid);

    /* 环境温湿度：读 sht4x 的缓存，不在这里触发 I2C 测量 */
    float env_temp = 0.0f;
    float env_rh = 0.0f;
    bool env_ok = sht4x_get_latest(&env_temp, &env_rh);

    snprintf(json, sizeof(json),
             "{\"state\":\"%s\",\"zones\":[%s],\"mqtt\":%s,\"ip\":\"%s\","
             "\"connected\":%s,\"provisioned\":%s,\"local\":%s,\"ssid\":\"%s\","
             "\"target\":%.0f,\"maxt\":%.0f,\"mode\":%d,\"power\":%s,"
             "\"hystAuto\":%.1f,\"hystHeat\":%.1f,\"hystEco\":%.1f,"
             "\"envT\":%.2f,\"envH\":%.2f,\"envOk\":%s,"
             "\"error\":\"%s\"}",
             page_state_name(), zones,
             aliyun_mqtt_is_connected() ? "true" : "false", ip,
             wifi_prov_is_connected() ? "true" : "false",
             wifi_prov_is_provisioned() ? "true" : "false",
             wifi_prov_is_local_mode() ? "true" : "false",
             ssid_esc,
             zone_ctrl_get_target(),
             zone_ctrl_get_max_target(),
             zone_ctrl_get_mode(),
             zone_ctrl_get_power() ? "true" : "false",
             zone_ctrl_get_hysteresis(ZONE_MODE_AUTO),
             zone_ctrl_get_hysteresis(ZONE_MODE_HEAT),
             zone_ctrl_get_hysteresis(ZONE_MODE_ECO),
             env_temp, env_rh,
             env_ok ? "true" : "false",
             wifi_prov_reason_text(wifi_prov_get_last_reason()));

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/* 扫描在后台任务里做：一轮扫描要两秒，同步做会把 httpd handler 卡住。
   前端轮询 /api/scan，拿到 scanning=false 时取结果。

   结果是「累积」的：每次刷新只扫一轮（扫描期间射频跳信道，SoftAP 发不出
   信标，连着热点的手机/电脑会掉线），扫到的新网络并进已有列表，
   反复刷新把列表补全。 */

/* 单轮最多保留的热点数：32 条足够覆盖常见环境，再多会让下面的 JSON 缓冲放不下 */
#define SCAN_BUF_MAX 32

static char s_scan_json[3072];   /* 放静态区：3KB 缓冲放在 httpd 任务栈上会爆栈 */

static volatile bool s_scan_running;
static volatile bool s_scan_has_result;   /* 已有结果待取，取走后清掉 */
static wifi_ap_record_t s_scan_result[SCAN_BUF_MAX];   /* 累积结果 */
static wifi_ap_record_t s_scan_round[SCAN_BUF_MAX];    /* 本轮原始结果 */
static int s_scan_count;

/**
 * 把本轮结果并进累积表：同名的网络只保留信号最强的一条。
 *
 * @param n 本轮扫描到的热点数
 */
static void scan_merge_round(int n)
{
    for (int i = 0; i < n; i++) {
        if (s_scan_round[i].ssid[0] == '\0') {
            continue;   /* 隐藏网络：名字都不知道，列出来也连不上 */
        }
        bool merged = false;
        for (int j = 0; j < s_scan_count; j++) {
            if (strcmp((const char *)s_scan_result[j].ssid,
                       (const char *)s_scan_round[i].ssid) == 0) {
                if (s_scan_round[i].rssi > s_scan_result[j].rssi) {
                    s_scan_result[j] = s_scan_round[i];
                }
                merged = true;
                break;
            }
        }
        if (!merged && s_scan_count < SCAN_BUF_MAX) {
            s_scan_result[s_scan_count++] = s_scan_round[i];
        }
    }
}

/**
 * 扫描任务入口：跑一轮扫描，把结果并进累积表并按信号排序，然后置位「有结果」标志。
 *
 * 跑完就自删，不常驻。
 */
static void scan_task(void *arg)
{
    int n = wifi_prov_scan(s_scan_round, SCAN_BUF_MAX);
    if (n > 0) {
        scan_merge_round(n);
        wifi_prov_sort_by_rssi(s_scan_result, s_scan_count);
    }
    s_scan_running = false;
    s_scan_has_result = true;
    vTaskDelete(NULL);
}

/**
 * GET /api/scan —— 返回扫描状态和热点列表。
 *
 * 扫描在后台任务里跑，这里只负责发起和取结果：scanning 为 true 表示还在扫，
 * 前端应继续轮询；为 false 时 list 里的内容才有效。
 */
static esp_err_t scan_get_handler(httpd_req_t *req)
{
    if (!require_login(req)) {
        return ESP_OK;
    }
    /* 没有正在进行的扫描、也没有待取的结果时，才发起新的一轮。
       否则扫描刚结束就会被下一次 GET 立刻重启，结果永远传不到前端。 */
    if (!s_scan_running && !s_scan_has_result) {
        s_scan_running = true;
        if (xTaskCreate(scan_task, "wifi_scan", 4096, NULL, 4, NULL) != pdPASS) {
            s_scan_running = false;
        }
    }

    size_t off = 0;

    /* 当前正连着的 SSID：没连上就是空串。前端拿它标出「已连接」 */
    char cur[33] = "";
    if (wifi_prov_is_connected()) {
        wifi_config_t cfg = { 0 };
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
            snprintf(cur, sizeof(cur), "%s", (char *)cfg.sta.ssid);
        }
    }
    char cur_esc[64];
    json_escape(cur_esc, sizeof(cur_esc), cur);

    off += snprintf(s_scan_json + off, sizeof(s_scan_json) - off,
                    "{\"scanning\":%s,\"current\":\"%s\",\"list\":[",
                    s_scan_running ? "true" : "false", cur_esc);

    int n = s_scan_running ? 0 : s_scan_count;
    if (!s_scan_running) {
        s_scan_has_result = false;   /* 结果已交付 */
    }

    for (int i = 0; i < n; i++) {
        char ssid[64];
        json_escape(ssid, sizeof(ssid),
                    s_scan_result[i].ssid[0] ? (char *)s_scan_result[i].ssid : "(隐藏网络)");
        off += snprintf(s_scan_json + off, sizeof(s_scan_json) - off,
                        "%s{\"ssid\":\"%s\",\"rssi\":%d,\"secure\":%d}",
                        (i == 0) ? "" : ",",
                        ssid, s_scan_result[i].rssi,
                        s_scan_result[i].authmode != WIFI_AUTH_OPEN);
    }
    snprintf(s_scan_json + off, sizeof(s_scan_json) - off, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s_scan_json);
    return ESP_OK;
}

/**
 * GET /api/target?value=25 —— 设置整机目标温度（整机只有一个，不是每路一个）。
 *
 * 超出 -10℃ ~ 用户设的上限 直接拒绝，避免把非法值写进 zone_ctrl。
 */
static esp_err_t target_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    float value = body_float(body, "value", zone_ctrl_get_target());
    free(body);
    if (value < -10.0f || value > zone_ctrl_get_max_target()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "目标温度超出范围");
        return ESP_OK;
    }
    zone_ctrl_set_target(value);
    ESP_LOGI(TAG, "目标温度设为 %.0f℃（上限 %.0f℃）",
             zone_ctrl_get_target(), zone_ctrl_get_max_target());

    char json[64];
    snprintf(json, sizeof(json), "{\"target\":%.0f}", zone_ctrl_get_target());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/maxt?value=40 —— 设置目标温度上限（设置页的「最高温度」）。
 *
 * 合法区间 0~100℃。调低到当前目标温度以下时 zone_ctrl 会把目标一起拉下来。
 */
static esp_err_t maxt_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    float value = body_float(body, "value", zone_ctrl_get_max_target());
    free(body);
    if (value < ZONE_MAX_TARGET_MIN_C || value > ZONE_MAX_TARGET_MAX_C) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "温度上限超出范围");
        return ESP_OK;
    }
    zone_ctrl_set_max_target(value);
    ESP_LOGI(TAG, "温度上限设为 %.0f℃（当前目标 %.0f℃）",
             zone_ctrl_get_max_target(), zone_ctrl_get_target());

    char json[64];
    snprintf(json, sizeof(json), "{\"maxt\":%.0f,\"target\":%.0f}",
             zone_ctrl_get_max_target(), zone_ctrl_get_target());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/mode?mode=3 —— 设置整机模式。
 *
 * 只接受 0 自动 / 3 制热 / 5 节能：物模型里还有 2 制冷、4 通风，
 * 但本机只有加热继电器，放行这两档没有意义。
 */
static esp_err_t mode_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    int mode = (int)body_float(body, "mode", zone_ctrl_get_mode());
    free(body);
    if (mode != ZONE_MODE_AUTO && mode != ZONE_MODE_HEAT && mode != ZONE_MODE_ECO) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "不支持的模式");
        return ESP_OK;
    }
    zone_ctrl_set_mode(mode);
    ESP_LOGI(TAG, "模式设为 %d", mode);

    char json[32];
    snprintf(json, sizeof(json), "{\"mode\":%d}", mode);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/hyst?mode=3&value=0.7 —— 设置某个模式的回差。
 *
 * mode 只接受 0 自动 / 3 制热 / 5 节能；回差 0~10℃，精度 0.1℃。
 */
static esp_err_t hyst_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    int mode = (int)body_float(body, "mode", ZONE_MODE_AUTO);
    if (mode != ZONE_MODE_AUTO && mode != ZONE_MODE_HEAT && mode != ZONE_MODE_ECO) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "不支持的模式");
        return ESP_OK;
    }
    float value = body_float(body, "value", zone_ctrl_get_hysteresis(mode));
    free(body);
    if (value < ZONE_HYST_MIN_C || value > ZONE_HYST_MAX_C) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "回差超出范围");
        return ESP_OK;
    }
    zone_ctrl_set_hysteresis(mode, value);

    char json[32];
    snprintf(json, sizeof(json), "{\"hyst\":%.1f}", zone_ctrl_get_hysteresis(mode));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/power?on=1 —— 整机温控总开关，关掉后所有加热模块都不工作。
 */
static esp_err_t power_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    int on = (int)body_float(body, "on", zone_ctrl_get_power() ? 1 : 0);
    free(body);
    zone_ctrl_set_power(on != 0);
    ESP_LOGI(TAG, "温控总开关 %s", on ? "开启" : "关闭");

    char json[32];
    snprintf(json, sizeof(json), "{\"power\":%s}", on ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/zones?mask=63 —— 设置启用哪些温室。
 *
 * mask 是位掩码：bit0 = 温室1 …… bit5 = 温室6，取值 0 ~ 63。
 * 0 是合法值（一个都不启用，整机不加热），页面会引导用户去设置里勾选。
 */
static esp_err_t zones_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    int mask = body_int(body, "mask", -1);
    free(body);

    /* 用 JSON 回错误而不是 httpd_resp_send_err：页面统一按 JSON 解析，
       回 HTML 错误页会让前端走到 catch 分支，提示变成「请求超时」。 */
    if (mask < 0 || mask > (int)ZONE_ALL_MASK) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"温室掩码超出范围（0~63）\"}");
        return ESP_OK;
    }

    zone_ctrl_set_enabled_mask((uint32_t)mask);
    ESP_LOGI(TAG, "启用的温室掩码设为 0x%02x", mask);

    char json[64];
    snprintf(json, sizeof(json), "{\"ok\":true,\"mask\":%d}", mask);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/relay?zone=1&state=0 —— 设置某一路的手动接管状态（调试用）。
 *
 * state：0 自动（交回温控逻辑）/ 1 强制开 / 2 强制关。
 * zone 从 1 开始，与页面上「温室N」的编号一致；zone=0 表示全部路一起设。
 *
 * 手动接管不写 NVS，重启后自动恢复温控控制。
 */
static esp_err_t relay_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    int zone = (int)body_float(body, "zone", 0);
    int state = (int)body_float(body, "state", 0);
    free(body);

    if (zone < 0 || zone > ZONE_COUNT) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "温室编号超出范围");
        return ESP_OK;
    }
    if (state < 0 || state > 2) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "状态只能是 0/1/2");
        return ESP_OK;
    }

    /* 未启用的温室在整机上等于不存在，调试也不许把它点着。
       要调试接线，先去「启用的温室」里勾上。
       必须在这里拦，不能只靠 zone_ctrl_set_manual 内部忽略 ——
       否则接口照样回 200 manual=1，页面和实际状态对不上。 */
    if (zone != 0 && !zone_ctrl_is_enabled(zone - 1)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"该温室未启用\"}");
        return ESP_OK;
    }

    if (zone == 0) {
        for (int i = 0; i < ZONE_COUNT; i++) {
            zone_ctrl_set_manual(i, (zone_manual_t)state);
        }
    } else {
        zone_ctrl_set_manual(zone - 1, (zone_manual_t)state);
    }
    ESP_LOGI(TAG, "继电器接管 %s", state == 0 ? "交回自动" :
             state == 1 ? "强制开" : "强制关");
    char json[48];
    snprintf(json, sizeof(json), "{\"zone\":%d,\"manual\":%d}", zone, state);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /timer —— 定时设置页。
 */
static esp_err_t timer_page_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_TIMER_HTML);
}

/**
 * GET /api/timer —— 定时任务列表 + 设备当前时间。
 *
 * valid 为 false 表示设备还没对上网络时间，此时定时任务不会执行。
 */
static esp_err_t timer_list_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    sched_task_t tasks[SCHED_MAX_TASKS];
    int n = scheduler_get_tasks(tasks, SCHED_MAX_TASKS);

    /* 每条任务约 60 字节，8 条加上其余字段，1KB 足够 */
    char json[1024];
    int off = snprintf(json, sizeof(json), "{\"valid\":%s,\"time\":\"",
                       scheduler_time_valid() ? "true" : "false");

    int y, mo, d, h, mi, se;
    scheduler_get_time(&y, &mo, &d, &h, &mi, &se);
    off += snprintf(json + off, sizeof(json) - off, "%04d-%02d-%02d %02d:%02d:%02d",
                    y, mo, d, h, mi, se);

    off += snprintf(json + off, sizeof(json) - off, "\",\"tasks\":[");
    for (int i = 0; i < n; i++) {
        off += snprintf(json + off, sizeof(json) - off,
                        "%s{\"i\":%d,\"on\":%d,\"h\":%u,\"m\":%u,\"s\":%u,"
                        "\"days\":%u,\"en\":%d}",
                        i ? "," : "", i, tasks[i].on ? 1 : 0,
                        tasks[i].hour, tasks[i].minute, tasks[i].second,
                        tasks[i].days, tasks[i].enabled ? 1 : 0);
    }
    snprintf(json + off, sizeof(json) - off, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/timer/add —— 添加一条定时任务。
 *
 * 参数：on（1 开机 / 0 关机）、hour、min、sec、days（星期位掩码）。
 *
 * 定时表存在设备本地，定时表会作为物模型属性定时上报到云端，
 * 云端改动则通过属性下发回写到本地，两边最终一致。
 */
static esp_err_t timer_add_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }

    sched_task_t t = {
        .on = body_int(body, "on", 1) != 0,
        .hour = (uint8_t)body_int(body, "hour", 0),
        .minute = (uint8_t)body_int(body, "min", 0),
        .second = (uint8_t)body_int(body, "sec", 0),
        .days = (uint8_t)body_int(body, "days", SCHED_DAILY),
        .enabled = true,
    };
    free(body);

    esp_err_t err = scheduler_add_task(&t);
    if (err != ESP_OK) {
        char json[96];
        snprintf(json, sizeof(json),
                 "{\"ok\":false,\"msg\":\"%s\"}",
                 err == ESP_ERR_NO_MEM ? "定时任务已满" : "参数不合法");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, json);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "网页添加定时：%02d:%02d:%02d → %s", t.hour, t.minute, t.second,
             t.on ? "开机" : "关机");
    char json[32];
    snprintf(json, sizeof(json), "{\"ok\":true}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/timer/del?index=0 —— 删除一条定时任务。
 */
static esp_err_t timer_del_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    int index = body_int(body, "index", -1);
    free(body);
    esp_err_t err = scheduler_remove_task(index);
    if (err != ESP_OK) {
        char json[96];
        snprintf(json, sizeof(json), "{\"ok\":false,\"msg\":\"%s\"}",
                 err == ESP_ERR_INVALID_ARG ? "序号越界" : "删除失败，稍后重试");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, json);
        return ESP_OK;
    }

    char json[32];
    snprintf(json, sizeof(json), "{\"ok\":true}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/timer/toggle?index=0&en=1 —— 启用或停用一条定时任务。
 */
static esp_err_t timer_toggle_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "请求体无效");
        return ESP_OK;
    }
    int index = body_int(body, "index", -1);
    int en = body_int(body, "en", 1);
    free(body);
    esp_err_t err = scheduler_set_enabled(index, en != 0);
    if (err != ESP_OK) {
        char json[96];
        snprintf(json, sizeof(json), "{\"ok\":false,\"msg\":\"%s\"}",
                 err == ESP_ERR_INVALID_ARG ? "序号越界" : "操作失败，稍后重试");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, json);
        return ESP_OK;
    }

    char json[32];
    snprintf(json, sizeof(json), "{\"ok\":true}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * Captive portal 劫持：手机连上配网热点后，系统会自动探测
 * captive.apple.com/hotspot-detect.html 之类的地址来判断「是否需要登录」。
 * 把这些没注册的路径一律 302 跳到配网页，用户点系统弹出的
 * 「此 Wi-Fi 需要登录」就直接落到配网页面，不用手输 IP。
 *
 * /api/ 前缀的路径不劫持，直接 404，否则前端轮询会拿到重定向而不是 JSON。
 */
static esp_err_t captive_portal_handler(httpd_req_t *req)
{
    if (strncmp(req->uri, "/api/", 5) == 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not Found");
        return ESP_OK;
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" WIFI_PROV_AP_IP "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}


/* ------------------------------------------------------------------ */
/* 登录相关                                                            */
/* ------------------------------------------------------------------ */

/**
 * GET /login —— 登录页。
 */
static esp_err_t login_page_handler(httpd_req_t *req)
{
    log_req(req);
    return send_page(req, PAGE_LOGIN_HTML);
}

/**
 * POST /login —— 校验用户名与口令。
 *
 * 成功时 web_auth_login() 已经把会话 Cookie 写进了响应头。
 *
 * 带 ?local=1 时表示「用户是从配网页的『仅本地使用』过来的」：
 * 登录成功后设备切到本地模式（只开热点、不连路由器）。
 */
static esp_err_t login_post_handler(httpd_req_t *req)
{
    log_req(req);

    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"请求无效\"}");
        return ESP_OK;
    }

    char user[32] = { 0 };
    char pass[64] = { 0 };
    body_get(body, "u", user, sizeof(user));
    body_get(body, "p", pass, sizeof(pass));
    free(body);

    /* 选了「仅本地使用」才走这条路的用户：登录后设备切本地模式 */
    char query[32] = { 0 };
    httpd_req_get_url_query_str(req, query, sizeof(query));
    bool to_local = (strstr(query, "local=1") != NULL);

    /* 配网模式（设备自己在开热点）下不给登录。
       备用热点是开放网络，任何人都能连上来；
       初始密码 123456 是公开的，放开登录等于把加热器交出去。
       配网时也不需要登录 —— 配网页不归登录管。

       本地模式是用户明确选的「就在本地控温」，要放行登录，
       否则用户拿到设备却控不了。 */
    if (wifi_prov_is_provisioning() && !wifi_prov_is_local_mode() && !to_local) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"配网模式下不能登录，请连上路由器后再试\"}");
        return ESP_OK;
    }

    bool ok = web_auth_login(req, user, pass);

    if (ok && to_local) {
        /* 标志是立即置位的，浏览器随后跳 / 拿到的就是本地模式的仪表盘。
           断开路由器由 wifi_prov 内部延时 1.5 秒做，不影响这次响应。 */
        wifi_prov_enable_local_mode();
        ESP_LOGI(TAG, "用户选择「仅本地使用」，已切换到本地模式");
    }

    char json[96];
    snprintf(json, sizeof(json), "{\"ok\":%s,\"msg\":\"%s\"}",
             ok ? "true" : "false",
             ok ? "" : "用户名或密码不对");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /logout —— 退出登录，跳回登录页。
 */
static esp_err_t logout_handler(httpd_req_t *req)
{
    log_req(req);
    web_auth_logout(req);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/login");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/**
 * GET /password —— 修改管理密码页。
 */
static esp_err_t password_page_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_PASSWORD_HTML);
}

/**
 * POST /api/password —— 修改管理密码。
 *
 * 不需要旧密码 —— 已经登录本身就证明了身份。
 * 改完之后全部会话作废（含当前），要重新用新口令登录。
 */
static esp_err_t api_password_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"请求无效\"}");
        return ESP_OK;
    }

    char new_pass[64] = { 0 };
    body_get(body, "new1", new_pass, sizeof(new_pass));
    free(body);

    bool ok = web_auth_change_password(req, new_pass);

    char json[96];
    snprintf(json, sizeof(json), "{\"ok\":%s,\"msg\":\"%s\"}",
             ok ? "true" : "false",
             ok ? "" : "新密码太短（至少 4 位）");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/auth —— 鉴权状态查询。
 *
 * 登录前也要能问，所以这个路径不在门禁里。
 * 只回两个布尔值，不含任何密钥。
 */
static esp_err_t api_auth_handler(httpd_req_t *req)
{
    log_req(req);
    char json[64];
    snprintf(json, sizeof(json), "{\"default_password\":%s,\"logged_in\":%s}",
             web_auth_password_is_default() ? "true" : "false",
             web_auth_check(req) ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * GET /api/wifi —— 当前连着的 WiFi 的凭据。
 *
 * 用来在配网页里显示「连的是哪个网络、密码是什么」。
 * 密码是回显给已登录的机主的 —— 局域网内的凭据，风险比能远程操控加热器的
 * 阿里云 DeviceSecret 低得多（后者是坚决不回显的）。
 */
static esp_err_t api_wifi_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char ssid[33] = { 0 };
    char password[64] = { 0 };

    if (!wifi_prov_get_credentials(ssid, sizeof(ssid), password, sizeof(password))) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"没有已保存的 WiFi 凭据\"}");
        return ESP_OK;
    }

    /* 密码里可能有引号、反斜杠、控制字符，必须转义后再拼进 JSON。
       缓冲按「每个字符最坏展开成 6 字节的 \\uXXXX」留足。 */
    char sesc[200];
    char pesc[400];
    json_escape(sesc, sizeof(sesc), ssid);
    json_escape(pesc, sizeof(pesc), password);

    char json[768];
    snprintf(json, sizeof(json),
             "{\"ok\":true,\"ssid\":\"%s\",\"password\":\"%s\",\"connected\":%s}",
             sesc, pesc, wifi_prov_is_connected() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * POST /api/wifi/disconnect —— 断开当前 WiFi 连接。
 *
 * 断开后会连已保存的凭据一起清掉（否则重连任务会把你连回去），
 * 设备回到配网模式，要用手机连它的热点重新配网。
 */
static esp_err_t api_wifi_disconnect_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    esp_err_t err = wifi_prov_disconnect();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, err == ESP_OK
                        ? "{\"ok\":true,\"msg\":\"已断开，设备回到配网模式\"}"
                        : "{\"ok\":false,\"msg\":\"断开失败\"}");
    return ESP_OK;
}

/**
 * GET /api/factory-reset —— 查询「长按 BOOT」是否已触发。
 *
 * 登录前也要能问（见 path_is_public），忘了密码的人正停在登录页。
 * 只回一个布尔值。
 */
static esp_err_t api_factory_reset_get_handler(httpd_req_t *req)
{
    log_req(req);
    char json[48];
    snprintf(json, sizeof(json), "{\"pending\":%s}",
             factory_reset_pending() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * POST /api/factory-reset —— 执行长按 BOOT 触发的操作。
 *
 * 表单字段 action：cancel / password / factory。
 *
 * 这个接口不要求登录 —— 它就是「忘了密码」的救命通道，要登录就自相矛盾了。
 * 安全性靠 factory_reset_pending()：那个标志只有物理长按 BOOT 8 秒才能置位，
 * 也就是必须有人站在设备旁边，而且 60 秒后就失效。
 */
static esp_err_t api_factory_reset_post_handler(httpd_req_t *req)
{
    log_req(req);

    char *body = body_read(req);
    char action[16] = "";
    if (body != NULL) {
        body_get(body, "action", action, sizeof(action));
        free(body);
    }

    bool ok = false;
    const char *msg = "";

    if (strcmp(action, "cancel") == 0) {
        factory_reset_clear_pending();
        ok = true;
    } else if (!factory_reset_pending()) {
        msg = "已超时，请重新长按设备上的 BOOT 键";
    } else if (strcmp(action, "password") == 0) {
        /* 只动口令：立即生效，不重启，WiFi 和其它设置都不碰 */
        ok = web_auth_reset_to_default();
        msg = ok ? "" : "恢复初始口令失败";
        /* 一次长按只给一次机会：用掉了就作废这次触发，
           否则同一次长按还能接着点「恢复出厂设置」。 */
        if (ok) {
            factory_reset_clear_pending();
        }
    } else if (strcmp(action, "factory") == 0) {
        /* 口令先恢复（web_auth 管的命名空间），其余由 factory_reset 清，
           清完等 BOOT 松开再重启。
           模型配置（含 API Key）也在这里清：Key 是用户的账号凭据，
           设备转手时不能留着。 */
        ok = web_auth_reset_to_default();
        if (ok) {
            ok = (llm_factory_reset() == ESP_OK);
        }
        if (ok) {
            ok = (task_factory_reset() == ESP_OK);
        }
        if (ok) {
            ok = (factory_reset_apply() == ESP_OK);
        }
        msg = ok ? "" : "恢复出厂设置失败";
    } else {
        msg = "未知操作";
    }

    char json[160];
    snprintf(json, sizeof(json), "{\"ok\":%s,\"msg\":\"%s\"}",
             ok ? "true" : "false", msg);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 模型配置                                                            */
/* ------------------------------------------------------------------ */

/* 连通性测试要发 HTTPS，是阻塞调用（最长 10 秒），而且吃栈：
   放在 httpd handler 里会把整个 Web 服务卡住、栈也会爆。
   所以 handler 只负责起一个一次性任务，结果写回静态区，网页轮询取。 */
#define LLM_TEST_STACK  14336   /* 实测 llm_test 吃约 11KB 栈，见 README 的踩坑记录 */
#define LLM_TEST_PRIO   5

static SemaphoreHandle_t s_llm_test_lock;
static bool s_llm_test_running;
static bool s_llm_test_done;
static bool s_llm_test_ok;
static char s_llm_test_reply[256];
static char s_llm_test_err[192];

/** 一次测试的参数。空串表示「用设备里存的那一份」。 */
typedef struct {
    char key[160];
    char url[128];
    char model[64];
} llm_test_args_t;

static void llm_test_task(void *arg)
{
    llm_test_args_t *a = (llm_test_args_t *)arg;
    char reply[256] = { 0 };
    char err[192] = { 0 };

    esp_err_t e = llm_test(a->key[0] ? a->key : NULL,
                           a->url[0] ? a->url : NULL,
                           a->model[0] ? a->model : NULL,
                           reply, sizeof(reply), err, sizeof(err));

    xSemaphoreTake(s_llm_test_lock, portMAX_DELAY);
    s_llm_test_done = true;
    s_llm_test_ok = (e == ESP_OK);
    snprintf(s_llm_test_reply, sizeof(s_llm_test_reply), "%s", reply);
    snprintf(s_llm_test_err, sizeof(s_llm_test_err), "%s", err);
    s_llm_test_running = false;
    xSemaphoreGive(s_llm_test_lock);

    free(a);
    vTaskDelete(NULL);
}

/** GET /llm —— 模型配置页 */
static esp_err_t llm_page_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    return send_page(req, PAGE_LLM_HTML);
}

/**
 * GET /api/llm —— 当前的模型配置。
 *
 * Key 只回末四位：它是账号凭据，页面上不完整回显（与阿里云 DeviceSecret 同一规矩）。
 */
static esp_err_t llm_api_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char key[160] = "";
    bool configured = (llm_get_key(key, sizeof(key)) == ESP_OK);
    char suffix[8] = "";
    size_t klen = strlen(key);
    if (configured && klen >= 4) {
        snprintf(suffix, sizeof(suffix), "%s", key + klen - 4);
    }
    memset(key, 0, sizeof(key));

    char url[128];
    char model[64];
    char vendor[16] = "";
    llm_get_endpoint(url, sizeof(url), model, sizeof(model));
    llm_get_vendor(vendor, sizeof(vendor));

    /* 端点与模型名是用户填的，进 JSON 前要转义 */
    char url_esc[300];
    char model_esc[160];
    char vendor_esc[48];
    json_escape(url_esc, sizeof(url_esc), url);
    json_escape(model_esc, sizeof(model_esc), model);
    json_escape(vendor_esc, sizeof(vendor_esc), vendor);

    char json[640];
    snprintf(json, sizeof(json),
             "{\"configured\":%s,\"suffix\":\"%s\",\"vendor\":\"%s\","
             "\"endpoint\":\"%s\",\"model\":\"%s\"}",
             configured ? "true" : "false", suffix, vendor_esc, url_esc, model_esc);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/**
 * POST /api/llm —— 保存模型配置。
 *
 * 四个字段**各自独立解析**：写成 `if (取a || 取b)` 会把后面的短路掉，
 * 那个字段根本没被解析，存进 NVS 的就是一个空值。
 */
static esp_err_t llm_api_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"请求体读不到或太大\"}");
        return ESP_OK;
    }

    char key[160] = "";
    char url[128] = "";
    char model[64] = "";
    char vendor[16] = "";
    bool has_key = body_get(body, "key", key, sizeof(key));
    bool has_url = body_get(body, "endpoint", url, sizeof(url));
    bool has_model = body_get(body, "model", model, sizeof(model));
    bool has_vendor = body_get(body, "vendor", vendor, sizeof(vendor));
    free(body);

    esp_err_t err = ESP_OK;
    /* Key 留空 = 沿用已保存的那一份（页面上是密码框，保存后不回显） */
    if (has_key && key[0] != '\0') {
        err = llm_set_key(key);
    }
    if (err == ESP_OK && has_url) {
        err = llm_set_endpoint(url, NULL);
    }
    if (err == ESP_OK && has_model) {
        err = llm_set_endpoint(NULL, model);
    }
    if (err == ESP_OK && has_vendor) {
        err = llm_set_vendor(vendor);
    }

    char json[128];
    if (err == ESP_OK) {
        snprintf(json, sizeof(json), "{\"ok\":true}");
    } else {
        snprintf(json, sizeof(json), "{\"ok\":false,\"msg\":\"%s\"}", esp_err_to_name(err));
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/** POST /api/llm/clear —— 清掉 API Key 与厂商选择（端点与模型名留着）。 */
static esp_err_t llm_api_clear_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    llm_clear_key();
    llm_set_vendor("");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/**
 * POST /api/llm/test —— 发起一次连通性测试（异步）。
 *
 * 传了值就用传的值试，**不落盘** —— 可以在保存之前先试。
 * 都在跑时回 409，让页面提示「上一次测试还没结束」。
 */
static esp_err_t llm_test_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    xSemaphoreTake(s_llm_test_lock, portMAX_DELAY);
    bool busy = s_llm_test_running;
    xSemaphoreGive(s_llm_test_lock);
    if (busy) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"上一次测试还没结束\"}");
        return ESP_OK;
    }

    char *body = body_read(req);
    if (body == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"请求体读不到或太大\"}");
        return ESP_OK;
    }

    llm_test_args_t *args = calloc(1, sizeof(*args));
    if (args == NULL) {
        free(body);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"内存不够\"}");
        return ESP_OK;
    }
    body_get(body, "key", args->key, sizeof(args->key));
    body_get(body, "endpoint", args->url, sizeof(args->url));
    body_get(body, "model", args->model, sizeof(args->model));
    free(body);

    xSemaphoreTake(s_llm_test_lock, portMAX_DELAY);
    s_llm_test_running = true;
    s_llm_test_done = false;
    s_llm_test_ok = false;
    s_llm_test_reply[0] = '\0';
    s_llm_test_err[0] = '\0';
    xSemaphoreGive(s_llm_test_lock);

    /* 钉在 APP_CPU：别和 WiFi 抢 PRO_CPU */
    BaseType_t ok = xTaskCreatePinnedToCore(llm_test_task, "llm_test", LLM_TEST_STACK,
                                            args, LLM_TEST_PRIO, NULL, 1);
    if (ok != pdPASS) {
        free(args);
        xSemaphoreTake(s_llm_test_lock, portMAX_DELAY);
        s_llm_test_running = false;
        xSemaphoreGive(s_llm_test_lock);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"起不了测试任务（内存不够）\"}");
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"started\":true}");
    return ESP_OK;
}

/** GET /api/llm/test —— 取上一次测试的结果（没跑完回 done:false）。 */
static esp_err_t llm_test_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    bool done;
    bool ok;
    char reply[256];
    char err[192];

    xSemaphoreTake(s_llm_test_lock, portMAX_DELAY);
    done = s_llm_test_done;
    ok = s_llm_test_ok;
    snprintf(reply, sizeof(reply), "%s", s_llm_test_reply);
    snprintf(err, sizeof(err), "%s", s_llm_test_err);
    xSemaphoreGive(s_llm_test_lock);

    httpd_resp_set_type(req, "application/json");
    if (!done) {
        httpd_resp_sendstr(req, "{\"done\":false}");
        return ESP_OK;
    }

    char reply_esc[640];
    char err_esc[480];
    json_escape(reply_esc, sizeof(reply_esc), reply);
    json_escape(err_esc, sizeof(err_esc), err);

    char json[1200];
    snprintf(json, sizeof(json), "{\"done\":true,\"ok\":%s,\"reply\":\"%s\",\"error\":\"%s\"}",
             ok ? "true" : "false", reply_esc, err_esc);
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 模型会话                                                            */
/* ------------------------------------------------------------------ */

/** 一次提问的请求体上限。JSON body，UTF-8 原样传：一个汉字 3 字节，500 字够用。 */
#define CHAT_BODY_MAX  2048

/** 分块发送的每块字节数：恒定 512，内存不随回复长度涨。 */
#define POLL_CHUNK  512

/* 快照放静态区：agent_reply_t 有 3KB，httpd 的栈只有 6KB。 */
static agent_reply_t s_poll_rep;
static SemaphoreHandle_t s_poll_lock;

/* -------------------------- 会话页 -------------------------- */

;

/** GET /chat —— 会话页 */
/**
 * POST /api/chat —— 投递一次提问。
 *
 * 请求体是 JSON `{"text":"…"}`，不是表单：表单编码会把一个汉字变成 9 字节
 * （`%XX%XX%XX`），512 字节的表单上限连一句话都装不下。
 */
static esp_err_t chat_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char *body = body_read_n(req, CHAT_BODY_MAX);
    if (body == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"提问太长或读不到\"}");
        return ESP_OK;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (root == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"请求格式不对\"}");
        return ESP_OK;
    }
    const cJSON *text = cJSON_GetObjectItem(root, "text");
    char question[AGENT_QUESTION_MAX] = "";
    if (cJSON_IsString(text) && text->valuestring != NULL) {
        snprintf(question, sizeof(question), "%s", text->valuestring);
    }
    cJSON_Delete(root);

    if (question[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"提问是空的\"}");
        return ESP_OK;
    }

    esp_err_t err = agent_ask(question);
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"上一条还在回答，等它答完\"}");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"提问太长（最多 500 字左右）\"}");
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/**
 * GET /api/chat/poll —— 取当前回复。
 *
 * 分块发送：回复可能有 3KB，一次性 malloc 一个大 JSON 再发，
 * 既吃堆又容易把堆切碎（网页每 250ms 轮一次，是头号碎片源）。
 * 这里恒定用 512 字节的块，切块落在 UTF-8 字符边界上。
 */
static esp_err_t chat_poll_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    xSemaphoreTake(s_poll_lock, portMAX_DELAY);
    agent_poll(&s_poll_rep);
    xSemaphoreGive(s_poll_lock);

    httpd_resp_set_type(req, "application/json");
    if (httpd_resp_sendstr_chunk(req, "{\"text\":\"") != ESP_OK) {
        return ESP_FAIL;
    }

    const char *p = s_poll_rep.text;
    size_t len = strlen(p);
    size_t off = 0;
    char part[POLL_CHUNK / 6 + 1];
    char chunk[POLL_CHUNK];

    while (off < len) {
        size_t n = len - off;
        /* 一块最多 512/6 字节：最坏情况下每个字节都要转义成 \uXXXX（6 字节） */
        if (n > POLL_CHUNK / 6) {
            n = POLL_CHUNK / 6;
        }
        /* 回退到字符边界：p[off+n] 是 UTF-8 续字节说明这个字还没切完 */
        while (n > 0 && ((unsigned char)p[off + n] & 0xC0) == 0x80) {
            n--;
        }
        memcpy(part, p + off, n);
        part[n] = '\0';
        json_escape(chunk, sizeof(chunk), part);
        if (httpd_resp_sendstr_chunk(req, chunk) != ESP_OK) {
            return ESP_FAIL;
        }
        off += n;
    }

    char tail[96];
    snprintf(tail, sizeof(tail), "\",\"done\":%s,\"error\":%s,\"active\":%s}",
             s_poll_rep.done ? "true" : "false",
             s_poll_rep.error ? "true" : "false",
             s_poll_rep.active ? "true" : "false");
    if (httpd_resp_sendstr_chunk(req, tail) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_sendstr_chunk(req, NULL);   /* NULL 结束分块 */
}

/** POST /api/chat/clear —— 清空会话历史与当前回复。 */
static esp_err_t chat_clear_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }
    agent_clear();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 任务列表                                                            */
/* ------------------------------------------------------------------ */

/**
 * GET /api/tasks —— 任务栏的完整快照。
 *
 * **分块发送**：任务多的时候 JSON 会长，一次性 malloc 一个大缓冲既吃堆
 * 又容易把堆切碎。这里一张卡片一块，恒定几百字节。
 */
static esp_err_t tasks_get_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");
    if (httpd_resp_sendstr_chunk(req, "{\"tasks\":[") != ESP_OK) {
        return ESP_FAIL;
    }

    int n = task_queue_count();
    bool first = true;
    for (int i = 0; i < n; i++) {
        task_card_t card;
        if (task_queue_at(i, &card) != ESP_OK) {
            continue;
        }

        /* 卡片底下挂的规则：一次只搬一条（task_t 有 380 字节，httpd 栈只有 6KB） */
        bool paused = false;
        const char *type_name = "任务";
        char rules[640] = "";
        size_t used = 0;

        for (int k = 0; k < card.task_count && k < TASK_RULES_PER_GROUP_MAX; k++) {
            task_t t;
            if (task_get(card.task_ids[k], &t) != ESP_OK) {
                continue;
            }
            if (t.state == TASK_ST_PAUSED) {
                paused = true;
            }
            if (k == 0) {
                type_name = task_type_name(t.type);
            }
            char when[96];
            char act[256];
            task_describe_when(&t, when, sizeof(when));
            task_describe_action(&t, act, sizeof(act));

            char one[400];
            snprintf(one, sizeof(one), "%s{\"when\":\"%.80s\",\"act\":\"%.200s\"}",
                     (k == 0) ? "" : ",", when, act);
            if (used + strlen(one) >= sizeof(rules)) {
                break;
            }
            used += (size_t)snprintf(rules + used, sizeof(rules) - used, "%s", one);
        }

        char title_esc[160];
        char source_esc[200];
        json_escape(title_esc, sizeof(title_esc), card.title);
        json_escape(source_esc, sizeof(source_esc), card.source);

        char buf[1100];
        snprintf(buf, sizeof(buf),
                 "%s{\"seq\":%d,\"title\":\"%s\",\"source\":\"%s\","
                 "\"type\":\"%s\",\"paused\":%s,\"rules\":[%s]}",
                 first ? "" : ",", i + 1, title_esc, source_esc,
                 type_name, paused ? "true" : "false", rules);
        if (httpd_resp_sendstr_chunk(req, buf) != ESP_OK) {
            return ESP_FAIL;
        }
        first = false;
    }

    /* 冲突对：输出任务栏序号，网页画成「1×2」 */
    int pa[TASK_GROUP_MAX * TASK_GROUP_MAX];
    int pb[TASK_GROUP_MAX * TASK_GROUP_MAX];
    int pairs = task_conflict_pairs(pa, pb, TASK_GROUP_MAX * TASK_GROUP_MAX);

    char tail[512];
    size_t off = (size_t)snprintf(tail, sizeof(tail), "],\"count\":%d,\"conflicts\":[", n);
    for (int i = 0; i < pairs && off + 32 < sizeof(tail); i++) {
        off += (size_t)snprintf(tail + off, sizeof(tail) - off, "%s{\"a\":%d,\"b\":%d}",
                                (i == 0) ? "" : ",", pa[i], pb[i]);
    }
    snprintf(tail + off, sizeof(tail) - off, "]}");
    if (httpd_resp_sendstr_chunk(req, tail) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_sendstr_chunk(req, NULL);   /* NULL 结束分块 */
}

/** 按序号取组号（越界返回 false）。 */
static bool seq_to_group(int seq, uint32_t *out_gid)
{
    if (seq < 1 || seq > task_queue_count()) {
        return false;
    }
    return task_group_id_at(seq, out_gid) == ESP_OK;
}

/** POST /api/task/delete —— 删掉一整条需求。 */
static esp_err_t task_delete_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char *body = body_read(req);
    int seq = body ? body_int(body, "seq", 0) : 0;
    free(body);

    uint32_t gid = 0;
    if (!seq_to_group(seq, &gid)) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"没有这条任务\"}");
        return ESP_OK;
    }

    esp_err_t err = task_delete_group(gid);
    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) {
        httpd_resp_sendstr(req, "{\"ok\":true}");
    } else {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"删除失败\"}");
    }
    return ESP_OK;
}

/** POST /api/task/pause —— 暂停 / 恢复一整条需求。 */
static esp_err_t task_pause_post_handler(httpd_req_t *req)
{
    log_req(req);
    if (!require_login(req)) {
        return ESP_OK;
    }

    char *body = body_read(req);
    int seq = body ? body_int(body, "seq", 0) : 0;
    int paused = body ? body_int(body, "paused", 0) : 0;
    free(body);

    uint32_t gid = 0;
    if (!seq_to_group(seq, &gid)) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"没有这条任务\"}");
        return ESP_OK;
    }

    esp_err_t err = task_set_group_paused(gid, paused != 0);
    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) {
        httpd_resp_sendstr(req, "{\"ok\":true}");
    } else {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"这条任务正在执行，等它跑完\"}");
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */

/**
 * 启动 HTTP 服务并注册全部路由。
 *
 * 路由条数受 max_uri_handlers 限制，注册失败会直接返回错误，
 * 因此加路由时必须同步调大这个值。
 */
esp_err_t web_server_start(void)
{
    /* 会话表与口令要在 httpd 起来之前就绪 */
    web_auth_init();

    /* 云端认证的口令比对回调：口令的哈希由 web_auth 持有，
       aliyun_thing 只负责把云端下发的哈希交给它比。
       必须在连上云端之前注册好，否则云端下发的认证一律判为不符。 */
    aliyun_thing_set_digest_checker(web_auth_verify_digest);

    /* BOOT 键监测也要早于 httpd：长按一旦触发，网页端要能立刻查到这个状态。
       失败不阻断启动 —— 只是没有「忘了密码」的兜底通道而已。 */
    factory_reset_init();

    /* 模型连通性测试的跨任务互斥：测试任务写结果，httpd 任务读结果 */
    if (s_llm_test_lock == NULL) {
        s_llm_test_lock = xSemaphoreCreateMutex();
        if (s_llm_test_lock == NULL) {
            ESP_LOGE(TAG, "创建模型测试互斥锁失败（内存不够）");
            return ESP_ERR_NO_MEM;
        }
    }

    /* 会话轮询的互斥：两个标签页同时轮询会互相踩同一个快照缓冲 */
    if (s_poll_lock == NULL) {
        s_poll_lock = xSemaphoreCreateMutex();
        if (s_poll_lock == NULL) {
            ESP_LOGE(TAG, "创建会话轮询互斥锁失败（内存不够）");
            return ESP_ERR_NO_MEM;
        }
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    /* 通配匹配：captive portal 靠它接住所有没注册的路径 */
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_uri_handlers = 60;   /* 路由条数（含通配）必须留够，超了 httpd 注册会失败 */
    cfg.stack_size = 6144;   /* handler 里要拼 1KB 以上的 JSON 缓冲，比默认栈大 */
    /* 并发连接数：浏览器开着好几个标签页时（每个标签页一条 keep-alive 连接），
       4 个连接会被占满 —— 新连接直接连不上，表现为「网页打不开」。
       lwIP 的 socket 数是 32（CONFIG_LWIP_MAX_SOCKETS），MQTT 占 2 个、
       captive DNS 1 个，8 个给 httpd 很宽裕。 */
    cfg.max_open_sockets = 8;

    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd 启动失败: %s", esp_err_to_name(err));
        return err;
    }

    /* 路由表：末两条通配路由负责 captive portal 劫持，
       因此 httpd 必须开启通配匹配（cfg.uri_match_fn）。
       表条数必须小于等于 max_uri_handlers。
       顺序有讲究：通配匹配是「按注册顺序取第一条命中的」，
       所以具体路径必须排在通配路由（斜杠星号）前面，否则会被它抢走。 */
    /* 写操作一律用 POST：GET 会被浏览器的预取、图片标签、跨站表单触发，
       那就是一条不需要任何凭据就能远程操控加热器的路。 */
    static const httpd_uri_t routes[] = {
        { .uri = "/",            .method = HTTP_GET,  .handler = root_get_handler },
        { .uri = "/settings",    .method = HTTP_GET,  .handler = settings_get_handler },
        { .uri = "/debug",       .method = HTTP_GET,  .handler = debug_get_handler },
        { .uri = "/zones",       .method = HTTP_GET,  .handler = zones_page_handler },
        { .uri = "/hyst",        .method = HTTP_GET,  .handler = hyst_page_handler },
        { .uri = "/timer",       .method = HTTP_GET,  .handler = timer_page_handler },
        { .uri = "/aliyun",      .method = HTTP_GET,  .handler = aliyun_page_handler },
        { .uri = "/password",    .method = HTTP_GET,  .handler = password_page_handler },
        { .uri = "/login",       .method = HTTP_GET,  .handler = login_page_handler },
        { .uri = "/login",       .method = HTTP_POST, .handler = login_post_handler },
        { .uri = "/logout",      .method = HTTP_GET,  .handler = logout_handler },
        { .uri = "/wifi",        .method = HTTP_POST, .handler = wifi_post_handler },
        { .uri = "/wifi-setup",  .method = HTTP_GET,  .handler = wifi_setup_handler },
        { .uri = "/setup",       .method = HTTP_GET,  .handler = setup_page_handler },
        { .uri = "/wifi-cancel", .method = HTTP_GET,  .handler = wifi_cancel_handler },
        { .uri = "/api/status",  .method = HTTP_GET,  .handler = status_get_handler },
        { .uri = "/api/scan",    .method = HTTP_GET,  .handler = scan_get_handler },
        { .uri = "/api/wifi",    .method = HTTP_GET,  .handler = api_wifi_get_handler },
        { .uri = "/api/wifi/disconnect", .method = HTTP_POST, .handler = api_wifi_disconnect_handler },
        { .uri = "/api/timer",   .method = HTTP_GET,  .handler = timer_list_handler },
        { .uri = "/api/auth",    .method = HTTP_GET,  .handler = api_auth_handler },
        { .uri = "/api/factory-reset", .method = HTTP_GET,  .handler = api_factory_reset_get_handler },
        { .uri = "/api/factory-reset", .method = HTTP_POST, .handler = api_factory_reset_post_handler },
        { .uri = "/api/aliyun",   .method = HTTP_GET,  .handler = aliyun_api_get_handler },
        { .uri = "/api/maxt",    .method = HTTP_POST, .handler = maxt_post_handler },
        { .uri = "/api/target",  .method = HTTP_POST, .handler = target_post_handler },
        { .uri = "/api/mode",    .method = HTTP_POST, .handler = mode_post_handler },
        { .uri = "/api/hyst",    .method = HTTP_POST, .handler = hyst_post_handler },
        { .uri = "/api/power",   .method = HTTP_POST, .handler = power_post_handler },
        { .uri = "/api/relay",   .method = HTTP_POST, .handler = relay_post_handler },
        { .uri = "/api/zones",   .method = HTTP_POST, .handler = zones_post_handler },
        { .uri = "/api/timer/add",    .method = HTTP_POST, .handler = timer_add_handler },
        { .uri = "/api/timer/del",    .method = HTTP_POST, .handler = timer_del_handler },
        { .uri = "/api/timer/toggle", .method = HTTP_POST, .handler = timer_toggle_handler },
        { .uri = "/api/aliyun",   .method = HTTP_POST, .handler = aliyun_api_post_handler },
        { .uri = "/api/password", .method = HTTP_POST, .handler = api_password_handler },
        { .uri = "/ota",        .method = HTTP_GET,  .handler = ota_page_handler },
        { .uri = "/api/ota",    .method = HTTP_GET,  .handler = ota_api_get_handler },
        { .uri = "/api/ota",    .method = HTTP_POST, .handler = ota_api_post_handler },
        { .uri = "/llm",         .method = HTTP_GET,  .handler = llm_page_handler },
        { .uri = "/api/llm",     .method = HTTP_GET,  .handler = llm_api_get_handler },
        { .uri = "/api/llm",     .method = HTTP_POST, .handler = llm_api_post_handler },
        { .uri = "/api/llm/clear", .method = HTTP_POST, .handler = llm_api_clear_handler },
        { .uri = "/api/llm/test",  .method = HTTP_POST, .handler = llm_test_post_handler },
        { .uri = "/api/llm/test",  .method = HTTP_GET,  .handler = llm_test_get_handler },
        { .uri = "/api/chat",      .method = HTTP_POST, .handler = chat_post_handler },
        { .uri = "/api/chat/poll", .method = HTTP_GET,  .handler = chat_poll_get_handler },
        { .uri = "/api/chat/clear", .method = HTTP_POST, .handler = chat_clear_post_handler },
        { .uri = "/api/tasks",       .method = HTTP_GET,  .handler = tasks_get_handler },
        { .uri = "/api/task/delete", .method = HTTP_POST, .handler = task_delete_post_handler },
        { .uri = "/api/task/pause",  .method = HTTP_POST, .handler = task_pause_post_handler },
        { .uri = "/*",           .method = HTTP_GET,  .handler = captive_portal_handler },
        { .uri = "/*",           .method = HTTP_HEAD, .handler = captive_portal_handler },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        err = httpd_register_uri_handler(s_httpd, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "注册路由 %s 失败: %s", routes[i].uri, esp_err_to_name(err));
            return err;
        }
    }

    /* 初始状态：有凭据且已连上 → 直接进主面板；否则从配网页开始。
     * 若在 httpd 起来之前就已连上，notify_connected() 会先把状态置成 SUCCESS，
     * 这里不能覆盖掉（否则会跳过成功页）。 */
    if (s_page == PAGE_PROVISION && wifi_prov_is_connected()) {
        s_page = PAGE_DASHBOARD;
    }

    ESP_LOGI(TAG, "HTTP 服务已启动");
    return ESP_OK;
}

/**
 * 通知 Web 层已连上路由器：页面切到成功页，SUCCESS_HOLD_MS 后自动进主面板。
 *
 * 只在配网页/连接中页时生效，主面板状态下不打断用户。
 */
void web_server_notify_connected(void)
{
    if (s_page == PAGE_CONNECTING || s_page == PAGE_PROVISION) {
        s_page = PAGE_SUCCESS;
        s_success_at = esp_timer_get_time();
        ESP_LOGI(TAG, "进入连接成功页，%d ms 后自动跳转主面板", SUCCESS_HOLD_MS);
    }
}

/**
 * 通知 Web 层 WiFi 已断开：页面退回配网页。
 *
 * 主面板状态下才退回，正在配网/连接中时不打断流程。
 */
void web_server_notify_disconnected(void)
{
    if (s_page == PAGE_DASHBOARD) {
        s_page = PAGE_PROVISION;
        ESP_LOGI(TAG, "WiFi 断开，页面退回配网页");
    }
}

/**
 * 取各路实测温度（单位 ℃）。
 *
 * @param out 输出数组
 * @param max 输出数组长度
 * @return 实际写入的个数
 */
int web_server_get_temperatures(float *out, int max)
{
    int n = (max < ZONE_COUNT) ? max : ZONE_COUNT;
    for (int i = 0; i < n; i++) {
        const zone_ctrl_state_t *z = zone_ctrl_get(i);
        out[i] = z ? z->current : 0.0f;
    }
    return n;
}

/**
 * 取温室路数。
 */
int web_server_zone_count(void)
{
    return ZONE_COUNT;
}

/**
 * 设置整机目标温度（℃），实际存到 zone_ctrl。
 */
void web_server_set_target(float target)
{
    zone_ctrl_set_target(target);
}

/**
 * 取整机目标温度（℃），实际来自 zone_ctrl。
 */
float web_server_get_target(void)
{
    return zone_ctrl_get_target();
}

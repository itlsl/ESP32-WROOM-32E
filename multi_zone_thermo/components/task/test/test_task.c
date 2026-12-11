/**
 * @file test_task.c
 * @brief 任务判定层的主机端单元测试。
 *
 * 重点验三件事：
 *   1. **越界要拒绝而不是钳制** —— 「模型想说 3 号，结果建成了 1 号」比拒绝更糟；
 *   2. **任务栏队列** —— 建完任务之后网页上到底看不看得见卡片；
 *   3. **描述与叶子展开** —— 网页卡片上显示的「何时 → 做什么」对不对。
 */
#include <stdio.h>
#include <string.h>

#include "arb.h"
#include "task_internal.h"

/* ---------------------------------------------------------------- 断言 */

static int s_failed;
static int s_checked;

#define CHECK(cond, ...)                                     \
    do {                                                     \
        s_checked++;                                         \
        if (!(cond)) {                                       \
            s_failed++;                                      \
            printf("  ❌ %s:%d  ", __FILE__, __LINE__);      \
            printf(__VA_ARGS__);                             \
            printf("\n");                                    \
        }                                                    \
    } while (0)

/* 替身提供的辅助函数（stub_store.c 里） */
void stub_store_reset(void);
int stub_store_saved_count(void);
int stub_store_removed_count(void);
int stub_store_erased_count(void);
void stub_cond_set(float value, bool ok);

/** 主机测试里的墙钟：固定一个时刻，任务判定才可重复。 */
static int64_t s_fake_now = 1765400000; /* 2025-12-11 前后 */

static int64_t fake_now(void)
{
    return s_fake_now;
}

void task_set_now_cb(task_now_cb_t cb);

/* ---------------------------------------------------------------- 夹具 */

/** 建一条「延迟 N 分钟、动作 a」的定时任务请求。 */
static task_req_t make_timer(const char *title, const task_action_t *a, int delay_min)
{
    task_req_t req;
    memset(&req, 0, sizeof(req));
    req.type = TASK_TYPE_TIMER;
    snprintf(req.title, sizeof(req.title), "%s", title);
    snprintf(req.source, sizeof(req.source), "%s", "测试原话");
    req.act = *a;
    req.delay_minutes = delay_min;
    req.daily_hour = -1;
    req.daily_min = -1;
    return req;
}

/** 建一条条件任务请求。 */
static task_req_t make_cond(const char *title, const task_action_t *a,
                            uint8_t src, float thr, uint8_t above)
{
    task_req_t req;
    memset(&req, 0, sizeof(req));
    req.type = TASK_TYPE_COND;
    snprintf(req.title, sizeof(req.title), "%s", title);
    snprintf(req.source, sizeof(req.source), "%s", "测试原话");
    req.act = *a;
    req.cond.src = src;
    req.cond.thr = thr;
    req.cond.above = above;
    req.cond.hold_sec = 0;
    req.daily_hour = -1;
    req.daily_min = -1;
    return req;
}

/* ---------------------------------------------------------------- 测试 */

/** 建一条任务之后，任务栏里应该有一张卡片。 */
static void test_add_then_card_visible(void)
{
    printf("建任务 → 任务栏出现卡片\n");
    task_clear_all(NULL, NULL);
    stub_store_reset();

    task_action_t a = { .act = TASK_ACT_ZONE, .zone = 3, .value = 1 };
    task_req_t req = make_timer("开 3 号", &a, 30);

    char reason[96] = "";
    CHECK(task_check(&req, reason, sizeof(reason)) == ESP_OK, "判定应该通过：%s", reason);

    uint32_t id = 0;
    esp_err_t err = task_add(&req, &id);
    CHECK(err == ESP_OK, "task_add 应该成功，实际 %d", err);
    CHECK(id != 0, "应该拿到任务编号");

    /* —— 网页卡片靠这几样东西 —— */
    CHECK(task_queue_count() == 1, "任务栏应该有 1 张卡片，实际 %d", task_queue_count());
    CHECK(task_group_seq_of(req.group_id) == 1, "序号应该是 1，实际 %d",
          task_group_seq_of(req.group_id));

    task_card_t card;
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该能取到第 0 张卡片");
    CHECK(strcmp(card.title, "开 3 号") == 0, "卡片标题不对：%s", card.title);
    CHECK(card.task_count == 1, "卡片应该挂 1 条规则，实际 %d", card.task_count);

    /* 卡片底下那条规则要能描述出来 */
    task_t t;
    CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "应该能取到规则");
    char when[96];
    char act[256];
    task_describe_when(&t, when, sizeof(when));
    task_describe_action(&t, act, sizeof(act));
    CHECK(when[0] != '\0', "「何时」不该是空的");
    CHECK(strstr(act, "温室3") != NULL, "「做什么」应该提到温室3：%s", act);
    printf("     when=%s | act=%s\n", when, act);

    CHECK(stub_store_saved_count() == 1, "应该落盘 1 条，实际 %d", stub_store_saved_count());
}

/** 越界一律拒绝，不钳制。 */
static void test_out_of_range_rejected(void)
{
    printf("越界参数一律拒绝\n");
    task_clear_all(NULL, NULL);

    char reason[96];

    /* 温室编号 7 —— 不存在 */
    task_action_t a = { .act = TASK_ACT_ZONE, .zone = 7, .value = 1 };
    task_req_t req = make_timer("越界", &a, 10);
    CHECK(task_check(&req, reason, sizeof(reason)) != ESP_OK, "温室 7 应该被拒绝");
    CHECK(task_add(&req, NULL) != ESP_OK, "越界任务不该建得出来");

    /* 继电器动作值 5 —— 只有 0/1/2 */
    task_action_t b = { .act = TASK_ACT_ZONE, .zone = 1, .value = 5 };
    req = make_timer("越界值", &b, 10);
    CHECK(task_check(&req, reason, sizeof(reason)) != ESP_OK, "动作值 5 应该被拒绝");

    /* 模式 1 —— 只有 0/2/3/4/5 */
    task_action_t c = { .act = TASK_ACT_MODE, .zone = 0, .value = 1 };
    req = make_timer("越界模式", &c, 10);
    CHECK(task_check(&req, reason, sizeof(reason)) != ESP_OK, "模式 1 应该被拒绝");

    /* 目标温度 150 */
    task_action_t d = { .act = TASK_ACT_TARGET, .zone = 0, .value = 150 };
    req = make_timer("越界温度", &d, 10);
    CHECK(task_check(&req, reason, sizeof(reason)) != ESP_OK, "目标 150℃ 应该被拒绝");

    /* 条件阈值超范围 */
    task_action_t e = { .act = TASK_ACT_ZONE, .zone = 1, .value = 1 };
    req = make_cond("越界阈值", &e, COND_SRC_ZONE1, 500.0f, 1);
    CHECK(task_check(&req, reason, sizeof(reason)) != ESP_OK, "阈值 500℃ 应该被拒绝");

    /* 条件源 9 —— 只有 1~8 */
    req = make_cond("越界源", &e, 9, 25.0f, 1);
    CHECK(task_check(&req, reason, sizeof(reason)) != ESP_OK, "条件源 9 应该被拒绝");

    /* 定时任务不给时间 */
    req = make_timer("没时间", &e, 0);
    CHECK(task_check(&req, reason, sizeof(reason)) != ESP_OK, "不给时间的定时任务应该被拒绝");

    /* 没标题 */
    req = make_timer("", &e, 10);
    CHECK(task_check(&req, reason, sizeof(reason)) != ESP_OK, "没标题应该被拒绝");

    CHECK(task_queue_count() == 0, "一条都不该建起来，实际 %d 张卡片", task_queue_count());
}

/** 合法边界值要能建起来。 */
static void test_valid_boundaries(void)
{
    printf("合法边界值能建起来\n");
    task_clear_all(NULL, NULL);

    char reason[96];

    /* 温室 0 = 全部 */
    task_action_t a = { .act = TASK_ACT_ZONE, .zone = ZONE_CH_ALL, .value = 2 };
    task_req_t req = make_timer("全部关", &a, 5);
    CHECK(task_check(&req, reason, sizeof(reason)) == ESP_OK, "温室 0 应该合法：%s", reason);
    CHECK(task_add(&req, NULL) == ESP_OK, "应该建得起来");

    /* 温室 6（最后一格）—— 跟上一条抢同一个资源且值不同，
       后说的赢：上一条是一次性任务，按规矩退场。
       所以这里验证的是「冲突时旧的一次性任务会让位」。 */
    task_action_t b = { .act = TASK_ACT_ZONE, .zone = 6, .value = 0 };
    req = make_timer("6 号交回", &b, 5);
    CHECK(task_check(&req, reason, sizeof(reason)) == ESP_OK, "温室 6 应该合法：%s", reason);
    CHECK(task_add(&req, NULL) == ESP_OK, "应该建得起来");
    CHECK(task_queue_count() == 1, "旧的一次性任务应该让位，只剩 1 张卡片，实际 %d",
          task_queue_count());

    /* 整机开关：不碰继电器，不冲突 */
    task_action_t p = { .act = TASK_ACT_POWER, .zone = 0, .value = 1 };
    req = make_timer("整机开机", &p, 5);
    CHECK(task_check(&req, reason, sizeof(reason)) == ESP_OK, "整机开关应该合法：%s", reason);
    CHECK(task_add(&req, NULL) == ESP_OK, "应该建得起来");

    /* 环境湿度作条件源 */
    task_action_t c = { .act = TASK_ACT_REMIND, .zone = 0, .value = 0 };
    req = make_cond("湿度提醒", &c, COND_SRC_ENV_HUMI, 80.0f, 1);
    CHECK(task_check(&req, reason, sizeof(reason)) == ESP_OK, "湿度条件应该合法：%s", reason);
    CHECK(task_add(&req, NULL) == ESP_OK, "应该建得起来");

    /* 阈值正好在边界上 */
    req = make_cond("边界", &c, COND_SRC_ZONE1, COND_TEMP_MAX_C, 1);
    CHECK(task_check(&req, reason, sizeof(reason)) == ESP_OK, "阈值等于上限应该合法");
    CHECK(task_add(&req, NULL) == ESP_OK, "应该建得起来");

    CHECK(task_queue_count() == 4, "应该建了 4 条需求，实际 %d", task_queue_count());
}

/** 叶子展开：一个动作一片，「全部温室」是掩码不是六片。 */
static void test_leaves(void)
{
    printf("叶子展开（掩码方案）\n");
    task_clear_all(NULL, NULL);

    task_action_t a = { .act = TASK_ACT_ZONE, .zone = ZONE_CH_ALL, .value = 1 };
    task_req_t req = make_timer("全部开", &a, 10);
    uint32_t id = 0;
    CHECK(task_add(&req, &id) == ESP_OK, "应该建得起来");

    task_t t;
    CHECK(task_get(id, &t) == ESP_OK, "应该取得到");

    task_leaf_t leaves[TASK_LEAF_MAX];
    int n = task_leaves(&t, leaves, TASK_LEAF_MAX);
    CHECK(n == 1, "一个动作应该是 1 片叶子，实际 %d", n);
    CHECK(leaves[0].res_mask == ARB_MASK_ZONE_ALL, "「全部温室」的掩码应该是 0x3F，实际 0x%04x",
          leaves[0].res_mask);
    CHECK(leaves[0].timed == 1, "定时任务的叶子 timed 应该是 1");

    /* 流程任务：每步一片 */
    task_req_t flow;
    memset(&flow, 0, sizeof(flow));
    flow.type = TASK_TYPE_FLOW;
    snprintf(flow.title, sizeof(flow.title), "%s", "流程");
    flow.daily_hour = -1;
    flow.daily_min = -1;
    flow.step_count = 3;
    for (int i = 0; i < 3; i++) {
        flow.steps[i].act.act = TASK_ACT_ZONE;
        flow.steps[i].act.zone = i + 1;
        flow.steps[i].act.value = 1;
        flow.steps[i].wait_sec = 60;
    }
    uint32_t fid = 0;
    CHECK(task_add(&flow, &fid) == ESP_OK, "流程应该建得起来");
    task_t ft;
    CHECK(task_get(fid, &ft) == ESP_OK, "应该取得到流程");
    n = task_leaves(&ft, leaves, TASK_LEAF_MAX);
    CHECK(n == 3, "3 步流程应该是 3 片叶子，实际 %d", n);
}

/** 任务栏满了要拒绝新建，不能悄悄挤掉老的。 */
static void test_queue_full(void)
{
    printf("任务栏满了拒绝新建\n");
    task_clear_all(NULL, NULL);

    task_action_t a = { .act = TASK_ACT_REMIND, .zone = 0, .value = 0 };
    for (int i = 0; i < TASK_GROUP_MAX; i++) {
        char title[32];
        snprintf(title, sizeof(title), "需求%d", i + 1);
        task_req_t req = make_timer(title, &a, 10 + i);
        CHECK(task_add(&req, NULL) == ESP_OK, "第 %d 条应该建得起来", i + 1);
    }
    CHECK(task_queue_count() == TASK_GROUP_MAX, "应该有 %d 张卡片", TASK_GROUP_MAX);

    task_req_t extra = make_timer("多出来的", &a, 99);
    esp_err_t err = task_add(&extra, NULL);
    CHECK(err == ESP_ERR_NO_MEM, "满了应该返回 NO_MEM，实际 %d", err);
    CHECK(task_queue_count() == TASK_GROUP_MAX, "不该挤掉老的，卡片数还是 %d",
          task_queue_count());
}

/** 同一组里可以挂多条规则（恒温器的两个分支）。 */
static void test_group_rules(void)
{
    printf("同一需求挂多条规则\n");
    task_clear_all(NULL, NULL);

    uint32_t gid = task_group_alloc();
    task_action_t on = { .act = TASK_ACT_ZONE, .zone = 2, .value = 1 };
    task_action_t off = { .act = TASK_ACT_ZONE, .zone = 2, .value = 2 };

    task_req_t r1 = make_cond("低于 20 开", &on, COND_SRC_ZONE2, 20.0f, 0);
    r1.group_id = gid;
    task_req_t r2 = make_cond("高于 25 关", &off, COND_SRC_ZONE2, 25.0f, 1);
    r2.group_id = gid;

    CHECK(task_add(&r1, NULL) == ESP_OK, "第一条规则应该建得起来");
    CHECK(task_add(&r2, NULL) == ESP_OK, "第二条规则应该建得起来");

    CHECK(task_queue_count() == 1, "两条规则应该合成 1 张卡片，实际 %d", task_queue_count());
    task_card_t card;
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该取得到卡片");
    CHECK(card.task_count == 2, "卡片应该挂 2 条规则，实际 %d", card.task_count);

    /* 同一组里的两条规则不算打架 */
    CHECK(!task_has_conflict(), "同一条需求里的规则不该算冲突");
}

/** 两条任务抢同一个输出要能报出冲突。 */
static void test_conflict(void)
{
    printf("冲突检测\n");
    task_clear_all(NULL, NULL);

    task_action_t on = { .act = TASK_ACT_ZONE, .zone = 3, .value = 1 };
    task_action_t off = { .act = TASK_ACT_ZONE, .zone = 3, .value = 2 };

    task_req_t r1 = make_cond("开 3 号", &on, COND_SRC_ZONE3, 20.0f, 0);
    task_req_t r2 = make_cond("关 3 号", &off, COND_SRC_ZONE3, 30.0f, 1);
    CHECK(task_add(&r1, NULL) == ESP_OK, "第一条应该建得起来");
    /* ⚠️ 两条要各自成组：r1 已经被 task_add 就地写了 group_id，
       不清回 0 的话第二条会落进第一条的组，冲突检测就失灵了。 */
    r2.group_id = 0;
    CHECK(task_add(&r2, NULL) == ESP_OK, "第二条应该建得起来");

    CHECK(task_has_conflict(), "两条任务抢温室 3 应该报冲突");

    int a[8];
    int b[8];
    int pairs = task_conflict_pairs(a, b, 8);
    CHECK(pairs == 1, "应该有 1 对冲突，实际 %d", pairs);
    if (pairs == 1) {
        CHECK(a[0] == 1 && b[0] == 2, "冲突对应该是 1×2，实际 %d×%d", a[0], b[0]);
    }

    /* 不碰同一个资源的两条任务不算冲突 */
    task_clear_all(NULL, NULL);
    task_action_t z1 = { .act = TASK_ACT_ZONE, .zone = 1, .value = 1 };
    task_action_t z2 = { .act = TASK_ACT_ZONE, .zone = 2, .value = 2 };
    task_req_t q1 = make_timer("1 号", &z1, 10);
    task_req_t q2 = make_timer("2 号", &z2, 20);
    task_add(&q1, NULL);
    task_add(&q2, NULL);
    CHECK(!task_has_conflict(), "不同温室的两条任务不该算冲突");
}

/** 改任务：只改给了的字段，位置不变。 */
static void test_modify(void)
{
    printf("改任务（增量 + 位置不变）\n");
    task_clear_all(NULL, NULL);

    task_action_t a = { .act = TASK_ACT_TARGET, .zone = 0, .value = 26 };
    task_req_t req = make_timer("降到 26", &a, 60);
    CHECK(task_add(&req, NULL) == ESP_OK, "应该建得起来");

    task_modify_t mod;
    memset(&mod, 0, sizeof(mod));
    mod.has_title = 1;
    snprintf(mod.title, sizeof(mod.title), "%s", "改成 18 度");

    char reason[96] = "";
    esp_err_t err = task_modify_group(req.group_id, &mod, reason, sizeof(reason));
    CHECK(err == ESP_OK, "改任务应该成功：%s", reason);

    task_card_t card;
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该取得到卡片");
    CHECK(strcmp(card.title, "改成 18 度") == 0, "标题应该改了：%s", card.title);
    CHECK(task_queue_count() == 1, "改完还是 1 张卡片");
    CHECK(task_group_seq_of(card.group_id) == 1, "位置应该还是第 1 条");
}

/** 删任务：整条需求一起删。 */
static void test_delete(void)
{
    printf("删任务\n");
    task_clear_all(NULL, NULL);
    stub_store_reset();

    task_action_t a = { .act = TASK_ACT_REMIND, .zone = 0, .value = 0 };
    task_req_t r1 = make_timer("第一条", &a, 10);
    task_req_t r2 = make_timer("第二条", &a, 20);
    task_add(&r1, NULL);
    task_add(&r2, NULL);
    CHECK(task_queue_count() == 2, "应该有 2 张卡片");

    CHECK(task_delete_group(r1.group_id) == ESP_OK, "删第一条应该成功");
    CHECK(task_queue_count() == 1, "应该剩 1 张卡片");

    task_card_t card;
    CHECK(task_queue_at(0, &card) == ESP_OK, "应该取得到剩下的卡片");
    CHECK(strcmp(card.title, "第二条") == 0, "剩下的应该是第二条：%s", card.title);
    CHECK(task_group_seq_of(card.group_id) == 1, "第二条应该顶到第 1 位");
}

/** 暂停 / 恢复。 */
static void test_pause(void)
{
    printf("暂停与恢复\n");
    task_clear_all(NULL, NULL);

    task_action_t a = { .act = TASK_ACT_REMIND, .zone = 0, .value = 0 };
    task_req_t req = make_timer("可暂停", &a, 30);
    CHECK(task_add(&req, NULL) == ESP_OK, "应该建得起来");

    CHECK(task_set_group_paused(req.group_id, true) == ESP_OK, "暂停应该成功");
    task_card_t card;
    task_queue_at(0, &card);
    task_t t;
    CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "应该取得到规则");
    CHECK(t.state == TASK_ST_PAUSED, "状态应该是已暂停，实际 %d", t.state);

    CHECK(task_set_group_paused(req.group_id, false) == ESP_OK, "恢复应该成功");
    CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "应该取得到规则");
    CHECK(t.state == TASK_ST_PENDING, "恢复后应该是待执行，实际 %d", t.state);
}

/** 恢复出厂清空任务表。 */
static void test_factory_reset(void)
{
    printf("恢复出厂\n");
    task_clear_all(NULL, NULL);
    stub_store_reset();

    task_action_t a = { .act = TASK_ACT_REMIND, .zone = 0, .value = 0 };
    task_req_t req = make_timer("要被清的", &a, 10);
    task_add(&req, NULL);
    CHECK(task_queue_count() == 1, "应该先有 1 张卡片");

    CHECK(task_factory_reset() == ESP_OK, "恢复出厂应该成功");
    CHECK(task_queue_count() == 0, "任务栏应该空了");
    CHECK(stub_store_erased_count() == 1, "应该擦了一次 NVS");
}

/**
 * @brief 回归：每条需求各占一张卡片，规则挂在自己那张上。
 *
 * 曾经的真 bug：新需求建卡片时插到了队尾，但代码以为它插在队头，
 * 于是第二条需求的规则被挂到第一张卡片上，第二张卡片是空的 ——
 * 网页上表现为「任务建了但卡片不见了」。
 */
static void test_each_demand_own_card(void)
{
    printf("回归：每条需求各占一张卡片\n");
    task_clear_all(NULL, NULL);

    /* 三条互不冲突的需求：不同温室、不同时刻 */
    task_action_t z1 = { .act = TASK_ACT_ZONE, .zone = 1, .value = 1 };
    task_action_t z2 = { .act = TASK_ACT_ZONE, .zone = 2, .value = 1 };
    task_action_t z3 = { .act = TASK_ACT_ZONE, .zone = 3, .value = 1 };

    task_req_t r1 = make_timer("开 1 号", &z1, 10);
    task_req_t r2 = make_timer("开 2 号", &z2, 20);
    task_req_t r3 = make_timer("开 3 号", &z3, 30);

    CHECK(task_add(&r1, NULL) == ESP_OK, "第一条应该建得起来");
    CHECK(task_add(&r2, NULL) == ESP_OK, "第二条应该建得起来");
    CHECK(task_add(&r3, NULL) == ESP_OK, "第三条应该建得起来");

    CHECK(task_queue_count() == 3, "应该有 3 张卡片，实际 %d", task_queue_count());

    /* 每张卡片都要有且只有 1 条规则，且标题对得上 */
    const char *want[3] = { "开 3 号", "开 2 号", "开 1 号" }; /* 新需求排最前面 */
    for (int i = 0; i < 3; i++) {
        task_card_t card;
        CHECK(task_queue_at(i, &card) == ESP_OK, "应该取得到卡片 %d", i);
        CHECK(card.task_count == 1, "卡片 %d 应该挂 1 条规则，实际 %d", i, card.task_count);
        CHECK(strcmp(card.title, want[i]) == 0, "卡片 %d 的标题应该是「%s」，实际「%s」",
              i, want[i], card.title);

        /* 规则要真的存在于表里，且能取到 */
        task_t t;
        CHECK(task_get(card.task_ids[0], &t) == ESP_OK, "卡片 %d 的规则应该取得到", i);
        CHECK(t.group_id == card.group_id, "卡片 %d 的规则应该属于同一个组", i);
    }

    /* 规则总数对得上：3 条 */
    CHECK(task_count() == 3, "表里应该有 3 条规则，实际 %d", task_count());
}

/* ---------------------------------------------------------------- 主函数 */

int main(void)
{
    printf("=== 任务判定层单元测试 ===\n");
    task_lock_init();
    task_set_now_cb(fake_now);

    test_add_then_card_visible();
    test_each_demand_own_card();
    test_out_of_range_rejected();
    test_valid_boundaries();
    test_leaves();
    test_queue_full();
    test_group_rules();
    test_conflict();
    test_modify();
    test_delete();
    test_pause();
    test_factory_reset();

    printf("\n共 %d 项检查，失败 %d 项\n", s_checked, s_failed);
    if (s_failed > 0) {
        printf("❌ 有失败\n");
        return 1;
    }
    printf("✅ 全部通过\n");
    return 0;
}

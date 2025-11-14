#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "nertc_protocol.h"
#include <rtdbg.h>          /* 如未开 ulog 用 rt_kprintf 亦可 */
#include "lv_log.h"

#define TAG     "NeRtc"
#define NERTC_DEFAULT_TEST_LICENSE "eyJhbGdvcml0aG0iOiJkZWZhdWx0IiwiY3JlZGVudGlhbCI6eyJhY3RpdmF0ZURhdGUiOjE3NTkxMjAyMTQsImV4cGlyZURhdGUiOjE3OTMyNDgyMTQsImxpY2Vuc2VLZXkiOiJ5dW54aW5Db21tb25UZXN0Iiwibm9uY2UiOiJQLW85S3o5RTI2WSJ9LCJzaWduYXR1cmUiOiJFcUt4c2s5TTFNWGp2dWE5Z3J4MGVYVkxxdHBrMm5aWUoyMHNIM0x4LzVMT0tFL3BOTktadDdmNG04eVE5ZWFIQmxHS2NaYUdmaVlNeTdtZ1pYTjVLVFRvZzk2K2RYZmhuZ1N4UG9YUDZBUkNHdHlmZ1N1SDFtbGlxYUYyNWVrWVlRQzUwV3V5ZHFMRzJyaDB1cVhrR05oSkhtVWtRdnVndU1sVlZjc2JLelRCNGRubmtzVVhOcm12aEZXQS9IUTNqd0kyYmFaOTNlMzM4UkFjYTRlVHBTeUhkb1EzRlNGVkpxUXBWRHlJVXhOb21ORXhJT1Z2bzN5dkdRcERLTldjVUFFejFQN1R0Z3ozS1U4RnZYT09sRXNPTU5UYzRxdU9JSWp1SWNRaE1aK2FrSHlDRURHSE04TUthYkdTU2JZOXN1NWVwdjZEZUZxWjEza29wK1pHK2c9PSIsInZlcnNpb24iOiIxLjAifQ=="
#define UID     6669

typedef struct {
    nertc_sdk_engine_t         engine;
    rt_event_t                 evt_join;
    rt_mutex_t                 lock;          
    bool                       joined;
    bool                       audio_opened;

    uint64_t                   cid;
    uint64_t                   uid;
    nertc_sdk_audio_config_t   reco_audio;
    char                       cname[32];
    char                       appkey[64];
    char                       license[1024];

    nertc_audio_cb_t           on_audio;
    nertc_ai_event_cb_t        on_ai_data;
} nertc_protocol_t;

static nertc_protocol_t *g_inst = RT_NULL;

/* ========== 静态回调（C 版本） ========== */
static void on_join_cb(const nertc_sdk_callback_context_t *ctx,
                       uint64_t cid, uint64_t uid,
                       nertc_sdk_error_code_e code,
                       uint64_t elapsed,
                       const nertc_sdk_recommended_config_t *reco)
{
    nertc_protocol_t *thiz = (nertc_protocol_t *)ctx->user_data;
    if (!thiz) return;
    if (code == NERTC_SDK_ERR_SUCCESS) {
        thiz->cid = cid;
        thiz->uid = uid;
        thiz->reco_audio = reco->recommended_audio_config;
        rt_mutex_take(thiz->lock, RT_WAITING_FOREVER);
        thiz->joined = true;
        rt_mutex_release(thiz->lock);
        rt_kprintf("onJoin ok cid:%lu uid:%lu\n", (rt_uint32_t)cid, (rt_uint32_t)uid); //to do fox print
    } else {
        rt_kprintf("onJoin fail %d", code);
    }
    rt_event_send(thiz->evt_join, 1);
}

static void on_disconnect_cb(const nertc_sdk_callback_context_t *ctx,
                             nertc_sdk_error_code_e code, int reason)
{
    nertc_protocol_t *thiz = (nertc_protocol_t *)ctx->user_data;
    if (!thiz) return;
    rt_mutex_take(thiz->lock, RT_WAITING_FOREVER);
    thiz->joined = false;
    rt_mutex_release(thiz->lock);
    rt_kprintf("onDisconnect %d reason:%d", code, reason);
}

static void on_audio_data_cb(const nertc_sdk_callback_context_t *ctx,
                             uint64_t uid,
                             nertc_sdk_media_stream_e st,
                             nertc_sdk_audio_encoded_frame_t *frame,
                             bool mute)
{
    nertc_protocol_t *thiz = (nertc_protocol_t *)ctx->user_data;
    if (!thiz || !thiz->on_audio) return;
    thiz->on_audio(frame->data, frame->length, frame->payload_type);
}

static void on_ai_data(const nertc_sdk_callback_context_t* ctx, nertc_sdk_ai_data_result_t* ai_data)
{
    nertc_protocol_t *thiz = (nertc_protocol_t *)ctx->user_data;
    if (!thiz || !thiz->on_audio) return;

    const char* type_str = ai_data->type;
    size_t type_len = ai_data->type_len;
    const char* data_str = ai_data->data;
    if (strstr(data_str, "audio.agent.speech_started") != NULL) {
        thiz->on_ai_data(PROTOCOL_TTS_START, NULL);
    } else if (strstr(data_str, "audio.agent.speech_stopped") != NULL) {
        thiz->on_ai_data(PROTOCOL_TTS_STOP, NULL);
    } else {
        
    }
}

static void on_asr_result(const nertc_sdk_callback_context_t* ctx, nertc_sdk_asr_caption_result_t* results, int result_count) {
    nertc_protocol_t *thiz = (nertc_protocol_t *)ctx->user_data;
    if (!thiz || !thiz->on_audio) return;

    for (int i = 0; i < result_count; i++) {
        nertc_sdk_asr_caption_result_t result = results[i];
        if (result.is_local_user) {
            thiz->on_ai_data(PROTOCOL_ASR_TEXT,  result.content);
        } else {
             thiz->on_ai_data(PROTOCOL_LLM_TEXT,  result.content);
        }
    }
}

/* ========== 单例 ========== */
struct nertc_protocol *nertc_protocol_get_instance(void)
{
    if (g_inst) return (struct nertc_protocol *)g_inst;

    srand(rt_tick_get());
    g_inst = rt_calloc(1, sizeof(*g_inst));
    if (!g_inst) return RT_NULL;

    g_inst->evt_join = rt_event_create("nertc_join", RT_IPC_FLAG_FIFO);
    if (!g_inst->evt_join) goto err;

    /* 默认测试 license */
    strcpy(g_inst->license, NERTC_DEFAULT_TEST_LICENSE);

    g_inst->lock = rt_mutex_create("nertc_lock", RT_IPC_FLAG_FIFO);
    if (!g_inst->lock) goto err;

    return (struct nertc_protocol *)g_inst;

err:
    rt_event_delete(g_inst->evt_join);
    rt_free(g_inst);
    g_inst = RT_NULL;
    return RT_NULL;
}

void nertc_protocol_destroy(void)
{
    if (!g_inst) return;
    if (g_inst->engine) {
        nertc_leave(g_inst->engine);
        nertc_destroy_engine(g_inst->engine);
    }
    rt_event_delete(g_inst->evt_join);
    rt_mutex_delete(g_inst->lock);
    rt_free(g_inst);
    g_inst = RT_NULL;
}

/* ========== 启动 ========== */
bool nertc_protocol_start(struct nertc_protocol *thiz, 
                        const char* appkey, 
                        const char* device_id, 
                        int in_rate, int out_rate, int channel, int duration, 
                        bool enable_server_aec)
{
    nertc_protocol_t *p = (nertc_protocol_t *)thiz;
    if (!p || p->engine) return false;

    /* 构造 SDK 配置 */
    nertc_sdk_config_t cfg = {0};
    cfg.app_key      = appkey;
    cfg.device_id    = device_id;
    cfg.force_unsafe_mode = 1;
    cfg.audio_config.sample_rate        = in_rate;
    cfg.audio_config.out_sample_rate    = out_rate;
    cfg.audio_config.frame_duration     = duration;
    cfg.audio_config.channels           = channel;
    cfg.audio_config.codec_type         = NERTC_SDK_AUDIO_CODEC_TYPE_OPUS;
    cfg.licence_cfg.license             = p->license;

    /* 外部网络适配层 */
    cfg.optional_config.enable_server_aec = enable_server_aec;
    cfg.optional_config.ext_net_handle = nertc_external_network_get_handle(); 
    cfg.optional_config.device_performance_level = NERTC_SDK_DEVICE_LEVEL_NORMAL;

    /* 回调表 */
    cfg.event_handler.on_join              = on_join_cb;
    cfg.event_handler.on_disconnect        = on_disconnect_cb;
    cfg.event_handler.on_audio_encoded_data= on_audio_data_cb;
    cfg.event_handler.on_ai_data           = on_ai_data;
    cfg.event_handler.on_asr_caption_result= on_asr_result;
    cfg.user_data = p;

    /* 创建引擎 */
    p->engine = nertc_create_engine(&cfg);
    if (!p->engine) return false;


    if (nertc_init(p->engine) != 0) {
        nertc_destroy_engine(p->engine);
        p->engine = RT_NULL;
        return false;
    }
    rt_kprintf("nertc_init success\n");

    // /* 随机房间号 80xxxx */
    uint32_t num = 100000 + (rand() % 900000);
    rt_snprintf(p->cname, sizeof(p->cname), "80%u", num);

    /* 加入频道 */
    rt_kprintf("nertc_join cname:%s\n", p->cname);
    if (nertc_join(p->engine, p->cname, "", UID) != 0)
        return false;

    // return true;
    /* 等待 onJoin 回调 */
    rt_uint32_t recved = 0;
    if (rt_event_recv(p->evt_join, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                      rt_tick_from_millisecond(10000), &recved) != RT_EOK)
        return false;

    rt_mutex_take(p->lock, RT_WAITING_FOREVER);
    bool j = p->joined;
    rt_mutex_release(p->lock);
    return j;
}

/* ========== 音频通道 ========== */
bool nertc_protocol_open_audio(struct nertc_protocol *thiz)
{
    nertc_protocol_t *p = (nertc_protocol_t *)thiz;
    rt_mutex_take(p->lock, RT_WAITING_FOREVER);
    bool j = p->joined;
    rt_mutex_release(p->lock);
    
    if (!p || !j) return false;
    if (nertc_start_ai(p->engine) != 0) return false;

    nertc_sdk_asr_caption_config_t asr_config;
    if (nertc_start_asr_caption(p->engine, &asr_config) != 0)  return false;

    rt_mutex_take(p->lock, RT_WAITING_FOREVER);
    p->audio_opened = true;
    rt_mutex_release(p->lock);
    return true;
}

void nertc_protocol_close_audio(struct nertc_protocol *thiz)
{
    nertc_protocol_t *p = (nertc_protocol_t *)thiz;
    if (!p) return;
    nertc_stop_ai(p->engine);
    rt_mutex_take(p->lock, RT_WAITING_FOREVER);
    p->audio_opened = false;
    rt_mutex_release(p->lock);
}

bool nertc_protocol_is_audio_opened(struct nertc_protocol *thiz)
{
    nertc_protocol_t *p = (nertc_protocol_t *)thiz;
    rt_mutex_take(p->lock, RT_WAITING_FOREVER);
    bool o = p->audio_opened;
    rt_mutex_release(p->lock);
    return p ? o : false;
}

/* ========== 发送音频 ========== */
bool nertc_protocol_send_audio(struct nertc_protocol *thiz, audio_data_type_t type,
                               const uint8_t *payload, size_t len)
{
    nertc_protocol_t *p = (nertc_protocol_t *)thiz;
    rt_mutex_take(p->lock, RT_WAITING_FOREVER);
    bool j = p->joined;
    rt_mutex_release(p->lock);
    if (!p || !j) return false;

    if (type == PROTOCOL_ENCODE_DATA) {
        nertc_sdk_audio_encoded_frame_t ef = {
            .data = (uint8_t *)payload,
            .length = len,
            .encoded_timestamp = 0
        };
        nertc_sdk_audio_config_t ac = {
            .sample_rate = p->reco_audio.sample_rate,
            .channels    = 1,
            .frame_duration = p->reco_audio.frame_duration
        };
        return nertc_push_audio_encoded_frame(p->engine,
                                                NERTC_SDK_MEDIA_MAIN_AUDIO,
                                                ac, 100, &ef) == 0;
    } else {
        nertc_sdk_audio_frame_t af;
        af.type = NERTC_SDK_AUDIO_PCM_16;
        af.data = (int16_t*)payload;
        af.length = len / sizeof(int16_t);
        return nertc_push_audio_frame(p->engine, NERTC_SDK_MEDIA_MAIN_AUDIO, &af);
    }
}

bool nertc_protocol_send_reference_audio(struct nertc_protocol *thiz, audio_data_type_t type,
                                        const uint8_t *payload, size_t len)
{
    nertc_protocol_t *p = (nertc_protocol_t *)thiz;
    rt_mutex_take(p->lock, RT_WAITING_FOREVER);
    bool j = p->joined;
    rt_mutex_release(p->lock);
    if (!p || !j) return false;

    if (type == PROTOCOL_ENCODE_DATA) {
        nertc_sdk_audio_encoded_frame_t ef = {
            .data = (uint8_t *)payload,
            .length = len,
            .encoded_timestamp = 0
        };
        return nertc_push_audio_reference_frame(p->engine,
                                                NERTC_SDK_MEDIA_MAIN_AUDIO,
                                                &ef,
                                                RT_NULL) == 0;
    } else {
        printf("!!!!!!!!! big error\n");
        nertc_sdk_audio_frame_t af;
        af.type = NERTC_SDK_AUDIO_PCM_16;
        af.data = (int16_t*)payload;
        af.length = len / sizeof(int16_t);
        return nertc_push_audio_reference_frame(p->engine,
                                                NERTC_SDK_MEDIA_MAIN_AUDIO,
                                                RT_NULL,
                                                &af) == 0;
    }
}         

/* ========== 回调注册 ========== */
void nertc_protocol_set_audio_callback(struct nertc_protocol *thiz,
                                       nertc_audio_cb_t cb)
{
    nertc_protocol_t *p = (nertc_protocol_t *)thiz;
    if (p) p->on_audio = cb;
}

void nertc_protocol_set_ai_event_callback(struct nertc_protocol *thiz,
                                            nertc_ai_event_cb_t cb)
{
    nertc_protocol_t *p = (nertc_protocol_t *)thiz;
    if (p) p->on_ai_data = cb;
}

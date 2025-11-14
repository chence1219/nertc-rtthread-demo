/*
 * nertc_protocol_test.c
 * 依次验证：
 * 1. 获取实例
 * 2. start 加入房间
 * 3. open 音频通道
 * 4. 查询通道是否已打开
 */

#include <rtthread.h>
#include <rtdbg.h>
#include "nertc_protocol.h"
#include "task_queue.h"
#include <rtdevice.h>
#include <stddef.h>
#include "opus.h"

#define APPKEY "" // your appkey
#define DEVICE_ID "luban_demo" //设备标识符

#define SOUND_DEVICE_NAME   "i2s0_sound"
#define IN_PCM_SAMPLE_RATE 8000
#define PCM_CHANNELS 1
#define PCM_DURATION_MS 20
#define DEVICE_SAMPLE_RATE 16000
#define DEVICE_CHUNK_SIZE 320
#define OUTPUT_VOLUME 30
#define MIC_GAIN 30
#define MAX_OPUS_PACKET_SIZE 2048

#define GetPcmSize(sampleRate, ch, ms) \
    ((size_t)(sampleRate) * (ch) * (ms) * 2ULL / 1000)

typedef enum {
    kDeviceStateUnknown = 0,
    kDeviceStateStarting,
    kDeviceStateIdle,
    kDeviceStateListening,
    kDeviceStateSpeaking,
    kDeviceStateFatalError
} device_state_t;

static const char* const STATE_STRINGS[] = {
    "unknown",
    "starting",
    "idle",
    "listening",
    "speaking",
    "fatal_error"
};

static const char* const EVENT_STRINGS[] = {
    "tts_start",
    "tts_stop",
    "llm_text",
    "asr_text"
};

struct audio_data_t {
    void *data;
    size_t bytes;
};

struct event_data_t {
    device_state_t state;
    void *data;
    size_t bytes;
};

static task_queue_t s_process_queue;
rt_thread_t s_main_thread;
static device_state_t s_app_state = 0;
static rt_device_t s_audio_dev = RT_NULL;
static struct OpusEncoder* s_audio_enc = RT_NULL;
static struct OpusDecoder* s_audio_dec = RT_NULL;
static bool s_enable_server_aec = true;

static void on_nertc_audio_data(const void *data, size_t bytes, nertc_sdk_audio_encode_payload_e type);
static void on_nertc_ai_event(ai_event_t event, const uint8_t *data);
static void set_device_state(device_state_t state);

static int audio_device_init(void);
static int audio_mic_init(void);
static int audio_player_init(void);
static void process_record_audio(void *param);
static void play_audio_data(void *param);

static int init_opus_codec();
static int resample(const uint8_t* in, int in_samples, int in_rate, uint8_t* out, int out_samples, int out_rate);
static void pcm_volume_apply(uint8_t *out, int samples, int volume);
static void pcm_gain_apply(uint8_t *out, int samples, int gain);

static void app_start(void *param)
{
    rt_kprintf("==== Application begin ====\n\n");

    s_app_state = kDeviceStateStarting;
    /* 1. 获取实例 */
    struct nertc_protocol *prot = nertc_protocol_get_instance();
    if (!prot) {
        set_device_state(kDeviceStateFatalError);
        rt_kprintf("get_instance failed\n");
        return;
    }
    rt_kprintf("1. get_instance ok\n");

    /* 2. start 加入房间 */
    nertc_protocol_set_audio_callback(prot, on_nertc_audio_data);
    nertc_protocol_set_ai_event_callback(prot, on_nertc_ai_event);
    if (!nertc_protocol_start(prot, APPKEY, DEVICE_ID, IN_PCM_SAMPLE_RATE, DEVICE_SAMPLE_RATE, PCM_CHANNELS, PCM_DURATION_MS, s_enable_server_aec)) {
        set_device_state(kDeviceStateFatalError);
        rt_kprintf("start failed\n");
        return;
    }
    rt_kprintf("2. nertc_protocol_start ok\n");

    uint8_t NERTC_MUTE_OPUS_PACKET[] = {0x00};
    nertc_protocol_send_audio(prot, PROTOCOL_ENCODE_DATA, NERTC_MUTE_OPUS_PACKET, sizeof(NERTC_MUTE_OPUS_PACKET));

    set_device_state(kDeviceStateIdle);
    rt_thread_mdelay(200);

    // open code and device
    if (RT_EOK != init_opus_codec()) {
        set_device_state(kDeviceStateFatalError);
        rt_kprintf("open_audio failed by opus codec init fail\n");
        return;
    }

    if (RT_EOK != audio_device_init()) {
        set_device_state(kDeviceStateFatalError);
        rt_kprintf("open audio mic device failed\n");
        return;
    }

    if (RT_EOK != audio_mic_init()) {
        set_device_state(kDeviceStateFatalError);
        rt_kprintf("open audio mic device failed\n");
        return;
    }

    if (RT_EOK != audio_player_init()) {
        set_device_state(kDeviceStateFatalError);
        rt_kprintf("open audio player device failed\n");
        return;
    }

    /* 3. 打开音频通道 */
    if (!nertc_protocol_open_audio(prot)) {
        set_device_state(kDeviceStateFatalError);
        rt_kprintf("open_audio failed\n");
        return;
    }
    rt_kprintf("3. open_audio ok\n");

    /* 4. 查询通道状态 */
    bool opened = nertc_protocol_is_audio_opened(prot);
    rt_kprintf("4. is_audio_opened = %s", opened ? "true" : "false\n");
    if (!opened)
        return;

    static uint8_t* s_mic_buf_16k = RT_NULL;
    int mic_buf_16k_size = GetPcmSize(DEVICE_SAMPLE_RATE, PCM_CHANNELS, PCM_DURATION_MS);
    if (s_mic_buf_16k == RT_NULL) {
        s_mic_buf_16k = rt_malloc(mic_buf_16k_size); //resample will use more than play_buf_size mempry
    }

    // 音频采集
    while(1) {
        int length = rt_device_read(s_audio_dev, 0, s_mic_buf_16k, mic_buf_16k_size); //20ms   

        struct audio_data_t *p = rt_malloc(sizeof(*p));
        if (!p) break;

        p->data = rt_malloc(length);
        if (!p->data) {
            rt_free(p);
            break;
        }
        memcpy(p->data, s_mic_buf_16k, length);
        p->bytes = length;

        if (task_queue_post(s_process_queue, process_record_audio, p) != RT_EOK) {
            rt_free(p->data);
            rt_free(p);
        }
    }
}

void on_nertc_audio_data(const void *data, size_t bytes,
                            nertc_sdk_audio_encode_payload_e type)
{
    struct audio_data_t *p = rt_malloc(sizeof(*p));
    if (!p) return;

    p->data = rt_malloc(bytes);
    if (!p->data) {
        rt_free(p);
        return;
    }
    memcpy(p->data, data, bytes);
    p->bytes = bytes;

    if (task_queue_post(s_process_queue, play_audio_data, p) != RT_EOK) {
        rt_free(p->data);
        rt_free(p);
    }
}

void on_nertc_ai_event(ai_event_t event, const uint8_t *data)
{
    printf("application event:%s data:%s\n", EVENT_STRINGS[event], data ? data : "");
    switch(event) {
        case PROTOCOL_TTS_START:
            set_device_state(kDeviceStateSpeaking);
            break;
        case PROTOCOL_TTS_STOP:
            set_device_state(kDeviceStateListening);
            break;
        case PROTOCOL_LLM_TEXT:
            break;
        case PROTOCOL_ASR_TEXT:
            break;
        default:
            break;
    }
}

void set_device_state_impl(void *param)
{
    struct event_data_t *p = (struct event_data_t *)param;
    device_state_t state = p->state;

    if (s_app_state == state) goto _exit;
    
    device_state_t previous_state = s_app_state;
    s_app_state = state;
    switch(s_app_state)
    {
        case kDeviceStateIdle:
            break;
        case kDeviceStateListening:
            break;
        case kDeviceStateSpeaking:
            if (!s_enable_server_aec && s_audio_dec) opus_decoder_ctl(s_audio_dec, OPUS_RESET_STATE);
            break;
        default:
            break;
    }


_exit:
    rt_free(p);
}

void set_device_state(device_state_t state)
{
    struct event_data_t *p = rt_malloc(sizeof(*p));
    if (!p) return;
    p->state = state;

    if (task_queue_post(s_process_queue, set_device_state_impl, p) != RT_EOK) {
        rt_free(p);
    }
}

int audio_device_init(void)
{
    s_audio_dev = rt_device_find(SOUND_DEVICE_NAME);         
    if (!s_audio_dev) {
        rt_kprintf("audio_player_init %s not found!\n", SOUND_DEVICE_NAME);
        return -RT_ERROR;
    }
    rt_device_open(s_audio_dev, RT_DEVICE_OFLAG_RDWR);

    return RT_EOK;
}

int audio_mic_init(void)
{
    struct rt_audio_caps caps = {0};
    caps.main_type               = AUDIO_TYPE_INPUT;
    caps.sub_type                = AUDIO_DSP_PARAM;
    caps.udata.config.samplerate = DEVICE_SAMPLE_RATE;
    caps.udata.config.channels   = PCM_CHANNELS;
    caps.udata.config.samplebits = 16;
    rt_device_control(s_audio_dev, AUDIO_CTL_CONFIGURE, &caps);

    // Start record stream
    int stream = AUDIO_STREAM_RECORD;
    rt_device_control(s_audio_dev, AUDIO_CTL_START, (void *)&stream);

    rt_thread_mdelay(100); 
    return RT_EOK;
}

int audio_player_init(void)
{
    struct rt_audio_caps caps = {
        .main_type = AUDIO_TYPE_OUTPUT,
        .sub_type  = AUDIO_DSP_PARAM,
        .udata.config = {
            .samplerate = DEVICE_SAMPLE_RATE,
            .channels   = PCM_CHANNELS,
            .samplebits = 16
        }
    };
    rt_device_control(s_audio_dev, AUDIO_CTL_CONFIGURE, &caps);

    /* 启动回放（打开 PA） */
    int stream = AUDIO_STREAM_REPLAY;
    rt_device_control(s_audio_dev, AUDIO_CTL_START, &stream);

    rt_thread_mdelay(100); 
    return RT_EOK;
}

void process_record_audio(void *param)
{
    struct audio_data_t *p = (struct audio_data_t *)param;
    if (!p || !s_audio_dev) 
        goto _exit;

    if (s_app_state != kDeviceStateListening && !s_enable_server_aec)
        goto _exit;

    if (s_app_state == kDeviceStateIdle)
        goto _exit;

    static uint8_t* s_record_buf = RT_NULL;
    static uint32_t s_record_buf_pos = 0;
    int record_buf_size = GetPcmSize(DEVICE_SAMPLE_RATE, PCM_CHANNELS, PCM_DURATION_MS) * 2; //resample will use more than record_buf_size mempry
    if (s_record_buf == RT_NULL) {
        s_record_buf = rt_malloc(record_buf_size); 
    }

    struct nertc_protocol *prot = nertc_protocol_get_instance();
    uint32_t frame_size = GetPcmSize(IN_PCM_SAMPLE_RATE, PCM_CHANNELS, PCM_DURATION_MS);

#if 1  //send pcm data
    int res = resample(p->data, p->bytes, DEVICE_SAMPLE_RATE, s_record_buf + s_record_buf_pos, record_buf_size, IN_PCM_SAMPLE_RATE);
    if (res < 0) {
        rt_kprintf("process_record_audio resample fail res: %d\n", resample);
        goto _exit;
    }
    pcm_gain_apply(s_record_buf + s_record_buf_pos, res, MIC_GAIN);

    s_record_buf_pos += res;

    if (s_record_buf_pos < frame_size) {
        // rt_kprintf("no enghth data s_record_buf_pos = %d frame_size = %d\n", s_record_buf_pos, frame_size);
        goto _exit; //数据不够
    }

    nertc_protocol_send_audio(prot, PROTOCOL_PCM_DATA, s_record_buf, frame_size);
    s_record_buf_pos -= frame_size;
    if (s_record_buf_pos > 0)
        memmove(s_record_buf, s_record_buf + frame_size, s_record_buf_pos);
#else // send opus data
    static uint8_t* s_opus = RT_NULL;
    if (s_opus == RT_NULL) {
        s_opus = rt_malloc(MAX_OPUS_PACKET_SIZE); 
    }

    memcpy(s_record_buf + s_record_buf_pos, p->data, p->bytes);
    pcm_gain_apply(s_record_buf + s_record_buf_pos, p->bytes, MIC_GAIN);
    s_record_buf_pos += p->bytes;

    if (s_record_buf_pos < frame_size) {
        // rt_kprintf("no enghth data s_record_buf_pos = %d frame_size = %d\n", s_record_buf_pos, frame_size);
        goto _exit; //数据不够
    }

    while (s_record_buf_pos >= frame_size) {
        opus_int16* pcm = (opus_int16*)(s_record_buf);
        int samples = frame_size / 2;
        int ret = opus_encode(s_audio_enc, pcm, samples, s_opus, MAX_OPUS_PACKET_SIZE);

        if (ret < 0) {
            rt_kprintf("Failed to encode audio, error code: %ld", ret);
            goto _exit;
        }
        s_record_buf_pos -= frame_size;
        if (s_record_buf_pos > 0)
            memmove(s_record_buf, s_record_buf + frame_size, s_record_buf_pos);
        // nertc_protocol_send_audio(prot, PROTOCOL_ENCODE_DATA, opus, ret);
    }
#endif
_exit:
    if (p->data) rt_free(p->data);
    if (p) rt_free(p);
}

void play_audio_data(void *param)
{
    struct audio_data_t *p = (struct audio_data_t *)param;
    if (!p || !s_audio_dev || !s_audio_dec) {
        goto _exit;
    }

    if (s_app_state == kDeviceStateIdle || (s_app_state != kDeviceStateSpeaking && !s_enable_server_aec)) {
        // rt_kprintf("play_audio_data state: %s not match\n", STATE_STRINGS[s_app_state]);
        goto _exit;
    }

    static int16_t* s_play_buf = RT_NULL;
    int play_buf_size = GetPcmSize(DEVICE_SAMPLE_RATE, PCM_CHANNELS, PCM_DURATION_MS) * 2;  //resample will use more than play_buf_size mempry
    if (s_play_buf == RT_NULL) {
        s_play_buf = rt_malloc(play_buf_size);
    }

    int res = opus_decode(s_audio_dec, p->data, p->bytes, s_play_buf, play_buf_size, 0);
    if (res < 0) {
        rt_kprintf("Failed to decode audio, error code: %d\n", res);
        goto _exit;
    }
 
    // aec reference packet
    struct nertc_protocol *prot = nertc_protocol_get_instance();
    nertc_sdk_audio_encoded_frame_t encoded_frame;
    encoded_frame.data = p->data;
    encoded_frame.length = p->bytes;
    nertc_protocol_send_reference_audio(prot, PROTOCOL_ENCODE_DATA, p->data,  p->bytes);

    int total_bytes = res * sizeof(int16_t);
    pcm_volume_apply((uint8_t *)s_play_buf, total_bytes, OUTPUT_VOLUME);

    int pos = 0;
    while (pos < total_bytes) {
        int len = (total_bytes - pos) > DEVICE_CHUNK_SIZE ? DEVICE_CHUNK_SIZE : (total_bytes - pos);
        rt_size_t ret = rt_device_write(s_audio_dev, 0, (uint8_t *)s_play_buf + pos, len);
        pos += ret;
    }

_exit:
    if (p->data) rt_free(p->data);
    if (p) rt_free(p);
}

int init_opus_codec()
{
    int error;
    s_audio_enc = opus_encoder_create(DEVICE_SAMPLE_RATE, PCM_CHANNELS, OPUS_APPLICATION_VOIP, &error);
    if (s_audio_enc == RT_NULL) {
        rt_kprintf("Failed to create audio encoder, error code: %d\n", error);
        return -RT_ERROR;
    }
    opus_encoder_ctl(s_audio_enc, OPUS_SET_BITRATE(64000));
    opus_encoder_ctl(s_audio_enc, OPUS_SET_DTX(1));
    opus_encoder_ctl(s_audio_enc, OPUS_SET_COMPLEXITY(s_enable_server_aec ? 0 : 5));

    s_audio_dec = opus_decoder_create(DEVICE_SAMPLE_RATE, PCM_CHANNELS, &error);
    if (s_audio_dec == RT_NULL) {
        rt_kprintf("Failed to create audio decoder, error code: %d\n", error);
        return -RT_ERROR;
    }

    return RT_EOK;
}

int resample(const uint8_t* in, int in_samples, int in_rate, uint8_t* out, int out_samples, int out_rate)
{
    if (in_rate == out_rate) {
        memcpy(out, in, in_samples);
        return in_samples;
    }

    const int16_t *src = (const int16_t *)in;
    int16_t       *dst = (int16_t *)out;

    if (in_rate == 8000 && out_rate == 16000) {
        /* 8k -> 16k ：每 1 样点插值 2 样点，简单线性 */
        int produced = 0;
        for (int i = 0; i < in_samples; ++i) {
            int16_t x0 = (i == 0) ? src[i] : src[i - 1];
            int16_t x1 = src[i];
            /* 输出两个点 */
            dst[0] = x0;
            dst[1] = (x0 + x1) >> 1;   /* 平均 */
            dst += 2;
            produced += 2;
        }
        return produced;
    }

    if (in_rate == 16000 && out_rate == 8000) {
        /* 16k -> 8k ：2 抽 1，先简单低通：两点平均 */
        int consumed = 0;
        for (int i = 0; i < in_samples; i += 2) {
            int32_t sum = (int32_t)src[i] + src[i + 1];
            *dst++ = (int16_t)(sum >> 1);
            consumed++;
        }
        return consumed;
    }

    /* 其他采样率不支持 */
    return -1;
}

void pcm_volume_apply(uint8_t *out, int samples, int volume)
{
    if (volume <= 0) {          /* 静音 */
        memset(out, 0, samples * 2);
        return;
    }
    if (volume >= 100)          /* 原声，无需处理 */
        return;

    int16_t *pcm = (int16_t *)out;
    int pcm_samples = samples / 2;
    for (int i = 0; i < pcm_samples; ++i) {
        int32_t s = (int32_t)pcm[i] * volume / 100;
        /* 饱和处理 */
        if (s > 32767)        s = 32767;
        else if (s < -32768)  s = -32768;
        pcm[i] = (int16_t)s;
    }
}

void pcm_gain_apply(uint8_t *out, int samples, int gain)
{
    if (gain <= 0) {
        // 增益为0或负值，不进行任何处理（保持原声）
        return;
    }

    int16_t *pcm = (int16_t *)out;
    int pcm_samples = samples / 2;
    for (int i = 0; i < pcm_samples; ++i) {
        // 计算增益：原值 * (1 + gain/100)
        int32_t s = (int32_t)pcm[i] * (100 + gain) / 100;
        
        /* 饱和处理 */
        if (s > 32767)        s = 32767;
        else if (s < -32768)  s = -32768;
        
        pcm[i] = (int16_t)s;
    }
}

#define NERTC_THREAD_NAME "app_main"
#define NERTC_THREAD_STACK_SIZE 1024 * 8
#define NERTC_THREAD_PRIORITY 15
#define NERTC_THREAD_TICK 10

#define NERTC_QUEUE_NAME "app_audio_process"
#define NERTC_QUEUE_STACK_SIZE 1024 * 12
#define NERTC_QUEUE_SIZE 30
#define NERTC_QUEUE_PRIORITY 10
#define NERTC_QUEUE_TICK 10

void app_create_process(void)
{
    s_main_thread = rt_thread_create(NERTC_THREAD_NAME, app_start,\
         RT_NULL, NERTC_THREAD_STACK_SIZE, NERTC_THREAD_PRIORITY, NERTC_THREAD_TICK);

    s_process_queue = task_queue_create(NERTC_QUEUE_NAME, NERTC_QUEUE_STACK_SIZE, NERTC_QUEUE_PRIORITY, NERTC_QUEUE_TICK, NERTC_QUEUE_SIZE);
}

void app_start_process(void)
{
    if (s_main_thread != RT_NULL) {
        rt_thread_startup(s_main_thread);
    } else {
        return -RT_ERROR;
    }
}

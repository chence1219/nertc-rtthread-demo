#ifndef _NERTC_PROTOCOL_H_
#define _NERTC_PROTOCOL_H_

#include <rtthread.h>
#include "nertc_sdk.h"
#include "nertc_external_network.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  PROTOCOL_TTS_START = 0,
  PROTOCOL_TTS_STOP = 1,
  PROTOCOL_LLM_TEXT = 2,
  PROTOCOL_ASR_TEXT = 3
} ai_event_t;

typedef enum {
  PROTOCOL_ENCODE_DATA = 0,
  PROTOCOL_PCM_DATA = 1
} audio_data_type_t;

/* 向前声明 C 接口 */
struct nertc_protocol;

/* 对外回调类型（原 std::function 改为函数指针） */
typedef void (*nertc_audio_cb_t)(const void *data, size_t bytes, nertc_sdk_audio_encode_payload_e type);
typedef void (*nertc_ai_event_cb_t)(ai_event_t event, const uint8_t *data);
typedef void (*nertc_void_cb_t)(void);

/* 与 C++ 版保持语义一致的启动/关闭/发送接口 */
struct nertc_protocol *nertc_protocol_get_instance(void);
void                 nertc_protocol_destroy(void);

bool nertc_protocol_start(struct nertc_protocol *thiz, 
                        const char* appkey, 
                        const char* device_id, 
                        int in_rate, int out_rate, int channel, int duration, 
                        bool enable_server_aec);
bool nertc_protocol_open_audio(struct nertc_protocol *thiz);
void nertc_protocol_close_audio(struct nertc_protocol *thiz);
bool nertc_protocol_is_audio_opened(struct nertc_protocol *thiz);
bool nertc_protocol_send_audio(struct nertc_protocol *thiz, audio_data_type_t type,
                               const uint8_t *payload, size_t len);
bool nertc_protocol_send_reference_audio(struct nertc_protocol *thiz, audio_data_type_t type,
                                        const uint8_t *payload, size_t len);

/* 注册业务层回调 */
void nertc_protocol_set_audio_callback(struct nertc_protocol *thiz,
                                       nertc_audio_cb_t cb);
void nertc_protocol_set_ai_event_callback(struct nertc_protocol *thiz,
                                            nertc_ai_event_cb_t cb);

#ifdef __cplusplus
}
#endif
#endif
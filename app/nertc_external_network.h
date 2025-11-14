#ifndef _NERTC_EXTERN_NETWORK_H_
#define _NERTC_EXTERN_NETWORK_H_

#include <rtthread.h>
#include <rthw.h>
#include "sys/socket.h"
#include <stdio.h>
#include <string.h>
#include "rtconfig.h"
#include "lv_log.h"
#include "nertc_sdk_ext_net.h"   // 原 SDK 里对 handle 的定义

#ifdef __cplusplus
extern "C" {
#endif

/* 单例 */
nertc_sdk_ext_net_handle_t* nertc_external_network_get_handle(void);
void                          nertc_external_network_destroy(void);

#ifdef __cplusplus
}
#endif
#endif
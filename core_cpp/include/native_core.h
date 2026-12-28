#ifndef NEKOBOX_NATIVE_CORE_H
#define NEKOBOX_NATIVE_CORE_H

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Core lifecycle ABI (compatible with libsingbox.h) ---- */
void CGoSetTunFd(int fd);
char *CGoStartSingBox(char *configPath);
char *CGoStopSingBox(void);
char *CGoSingBoxVersion(void);

/* ---- Validation ABI ---- */
char *CGoCheckConfigV1(char *configPath);
char *CGoValidateSRSFileV1(char *path);

/* ---- URL test ABI (V1/V2/V3 compatibility) ---- */
char *CGoTestStartSingBox(char *configPath);
char *CGoTestStartSingBoxV2(char *configPath, char *bindIfname);
char *CGoTestProxySingBox(char *tag, char *testURL, int timeoutMs);
char *CGoTestProxySingBoxV2(char *tag, char *testURL, int timeoutMs, char *expectStatus);
char *CGoTestStopSingBox(void);

char *CGoTestStartSingBoxV3(char *sessionId, char *configPath, char *bindIfname);
char *CGoTestProxySingBoxV3(char *sessionId, char *tag, char *testURL, int timeoutMs, char *expectStatus);
char *CGoTestStopSingBoxV3(char *sessionId);
char *CGoTestSessionInfoV3(char *sessionId);
char *CGoTestActiveSessionsV3(void);

/* ---- Native extensions: obfs-path traffic probe & process memory stats ---- */
typedef int (*NativeProtectFdCallback)(int fd);
void NativeSetProtectFdCallback(NativeProtectFdCallback cb);
void NativeSetObfsProbeKeyword(const char *keyword);
void NativeResetObfsTraffic(void);
char *NativeGetObfsTrafficJson(void);
char *NativeGetMemoryStatsJson(void);

#ifdef __cplusplus
}
#endif

#endif /* NEKOBOX_NATIVE_CORE_H */

/* Mi 9 capture profiles shared by Camera.app and cameracaptured. */
#ifndef CAMERA_CEPHEUS_H
#define CAMERA_CEPHEUS_H

#if defined(HAKIOS_CEPHEUS_REAR) && defined(HAKIOS_CEPHEUS_FRONT_ONLY)
#error "Choose one Mi 9 camera profile"
#endif
#if defined(HAKIOS_CEPHEUS_FORCE_ULTRA) && !defined(HAKIOS_CEPHEUS_REAR)
#error "The IMX481 test requires HAKIOS_CEPHEUS_REAR"
#endif
#if defined(HAKIOS_CEPHEUS_REAR) && !defined(HAKIOS_CEPHEUS_FORCE_ULTRA)
#define HAKIOS_CEPHEUS_REAR_PAIR 1
#endif
#define N104_WIDE_ID "com.apple.avfoundation.avcapturedevice.built-in_video:0"
#define N104_ULTRA_ID "com.apple.avfoundation.avcapturedevice.built-in_video:5"
#if defined(HAKIOS_CEPHEUS_REAR) || defined(HAKIOS_CEPHEUS_FRONT_ONLY)
#ifndef HAKIOS_CEPHEUS_CAMERA
#error "The Mi 9 camera profiles require HAKIOS_CEPHEUS_CAMERA"
#endif
#define HAKIOS_CEPHEUS_PROFILE 1
#ifdef HAKIOS_CEPHEUS_REAR
/* The one active port is selected by the kernel. Use its validated
 * frame identity, independent of the UI zoom or virtual port number. */
enum { CEPHEUS_FRONT = 0, CEPHEUS_WIDE = 1, CEPHEUS_ULTRA = 2 };
static inline unsigned
cepheus_avc_cores(unsigned sensor)
{
	if (sensor != CEPHEUS_WIDE && sensor != CEPHEUS_ULTRA) return 0;
#if defined(HAKIOS_CEPHEUS_AVC_USAGE1)
	return 0;
#elif defined(HAKIOS_CEPHEUS_LIMIT_RENDER)
	return 5;
#elif defined(HAKIOS_CEPHEUS_AVC_AUTO)
	return sensor == CEPHEUS_ULTRA ? 5 : 6;
#else
	return 6;
#endif
}
unsigned cepheus_active_avc_cores(void);
#ifdef HAKIOS_CEPHEUS_VENUS_APP
void cepheus_venus_recording_stopped(void);
#endif
#endif
#endif

#endif

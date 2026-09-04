#ifndef __CONFIG_H__
#define __CONFIG_H__
#if defined(XNU_ON_PI)
#include <TargetConditionals.h>
#define HAVE_QUARANTINE 0
#define HAVE_SANDBOX 0
#define HAVE_SECURITY 0
#else
#include <TargetConfig.h>
#define HAVE_QUARANTINE TARGET_HAVE_QUARANTINE
#define HAVE_SANDBOX TARGET_HAVE_SANDBOX
#define HAVE_SECURITY !TARGET_HAVE_EMBEDDED_SECURITY
#endif
#endif /* __CONFIG_H__ */

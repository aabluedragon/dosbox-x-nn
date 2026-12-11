#include "config.h"
#include "nn_version.h"
#include <nn_build_info.h>

const char *NN_BuildVersion() { return NN_BUILD_ID; }
const char *NN_BuildRevision() { return NN_BUILD_REVISION; }
const char *NN_WindowTitle() {
#ifdef C_OSFREE
    return "DOSBox-X-NN OSFREE " NN_BUILD_ID;
#else
    return "DOSBox-X-NN " NN_BUILD_ID;
#endif
}

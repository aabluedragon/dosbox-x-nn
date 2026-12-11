#ifndef DOSBOX_NN_VERSION_H
#define DOSBOX_NN_VERSION_H

/* The published DOSBox-X-NN release, as NukemNet's packages name it (YYYYMMDD or YYYYMMDD-N).
 * Build identity is generated separately; VERSION stays DOSBox-X's upstream release.
 * Set it before building a release: nukemnet/repackage.py refuses an executable that names another release. */
#define NN_RELEASE "20261120"

const char *NN_BuildVersion();
const char *NN_BuildRevision();
const char *NN_WindowTitle();

#endif

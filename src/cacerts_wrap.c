#include "bearssl.h"
#include "cacerts.c"
const br_x509_trust_anchor* const g_default_anchors = TAs;
const size_t g_default_anchor_count = TAs_NUM;

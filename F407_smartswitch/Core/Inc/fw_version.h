#ifndef FW_VERSION_H
#define FW_VERSION_H
/* Application version, carried in the image header (ssw_image.h). Bump for every release. */
#define FW_VERSION_MAJOR 0
#define FW_VERSION_MINOR 13
#define FW_VERSION_PATCH 0
#define FW_VERSION ((FW_VERSION_MAJOR << 16) | (FW_VERSION_MINOR << 8) | FW_VERSION_PATCH)
/* The string is made from the numbers above, so it can never disagree with the header. */
#define FW_VERSION_S2(x) #x
#define FW_VERSION_S1(x) FW_VERSION_S2(x)
#define FW_VERSION_STR FW_VERSION_S1(FW_VERSION_MAJOR) "." FW_VERSION_S1(FW_VERSION_MINOR) "." FW_VERSION_S1(FW_VERSION_PATCH)
#endif

// SPDX-License-Identifier: ISC
/**
 * @file
 * @brief Git version metadata embedded at build time.
 */
#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_GIT_VER_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_GIT_VER_H_

#ifdef __cplusplus
extern "C" { // the Microsoft compiler decorates a C++ variable's name
#endif

extern const char GIT_TAG[];  // semantic version tag (e.g., v1.2.3)
extern const char GIT_HASH[]; // short git hash (e.g., abc1234)

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_GIT_VER_H_ */

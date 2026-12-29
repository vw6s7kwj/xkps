#ifndef VERSION_H
#define VERSION_H

#define PSDM_NAME    "XKPS"
/* Test builds pass their own label and number (make VERSION=... BUILD_NUM=...) */
#ifndef PSDM_VERSION
#define PSDM_VERSION "1.00"
#endif
#ifndef PSDM_BUILD
#define PSDM_BUILD   255
#endif

/* The update notice (0.16.43, src/update.h): the GitHub repository ("owner/repo") whose releases carry new versions.
 * "" turns the notice off. See docs/ATUALIZACOES.md for how a release is published. */
#ifndef PSDM_UPDATE_REPO
#define PSDM_UPDATE_REPO ""
#endif
/* This app's title id: the daemon only installs an update whose pkg carries the same one */
#ifndef PSDM_TITLE_ID
#define PSDM_TITLE_ID "XKPS00001"
#endif

/* Not 8095 (Dump Forge), 8105 (OmniPad), 8090 (HearBridge) nor 8120 (BlueBird) */
#define PSDM_PORT    8130

#endif /* VERSION_H */

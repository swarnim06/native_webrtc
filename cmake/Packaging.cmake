# CPack packaging settings for distributing static/shared SDK artifacts.

set(CPACK_PACKAGE_NAME "rocc-webrtc-sdk")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_VENDOR "Philips ROCC")
set(CPACK_GENERATOR "TGZ;ZIP")
include(CPack)

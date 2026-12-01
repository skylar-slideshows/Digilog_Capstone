# After every build: will this image fit an update over the master link? (Core/Inc/fw_update.h: FW_IMAGE_MAX)
# Called from CMakeLists.txt's post-build step with -DBIN=<the .bin> -DLIMIT=<bytes>.
file(SIZE "${BIN}" size)
math(EXPR free "${LIMIT} - ${size}")
if(size GREATER LIMIT)
    message(WARNING "Bucket image ${size} bytes: too big for updates over the master link (at most ${LIMIT}). "
                    "Flash it with ST-Link, or build Release (-Os), which is much smaller than Debug (-O0).")
else()
    message(STATUS "Bucket image ${size} bytes: fits an update over the master link (${free} bytes to spare of ${LIMIT})")
endif()

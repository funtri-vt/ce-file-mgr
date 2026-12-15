# ----------------------------
# Makefile
# ----------------------------

NAME = FILEMGR
ICON = icon.png
DESCRIPTION = "TI-84 Plus CE File Manager"
COMPRESSED = YES
ARCHIVED = YES

CFLAGS = -Wall -Wextra -Oz
CXXFLAGS = -Wall -Wextra -Oz

# Automatically discovers all .c/.cpp files in src/ and links CE toolchain libraries
include $(shell cedev-config --makefile)
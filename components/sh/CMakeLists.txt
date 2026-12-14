# sh: a minimal command shell (sh.h) -- what an SSH session runs, and a
# built-in of the navigator. A firmware built-in while it is developed.
idf_component_register(
  SRCS "sh.c"
  INCLUDE_DIRS "."
  REQUIRES exec display keyboard
)

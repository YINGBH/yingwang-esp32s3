# campus_portal —— ESP-IDF 组件
# 零依赖：不 require 任何其它组件（HTTP 由调用方注入）
idf_component_register(
    SRCS "campus_portal.c" "campus_portal_builtin.c"
    INCLUDE_DIRS "include"
)

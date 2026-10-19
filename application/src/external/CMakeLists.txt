target_sources(app PRIVATE max6703a.c)
target_sources(app PRIVATE is25lp064.c)
target_sources(app PRIVATE tmp75.c)
target_sources(app PRIVATE tps25762.c)

target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../bsp
)

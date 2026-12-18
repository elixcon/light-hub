# What the hub's and the node's main components build alike. Included after
# idf_component_register, whose COMPONENT_LIB these use.

# The driver's callbacks into the stack go through radio_coex.c, which counts
# every frame sent (by the driver's verdict) and received - see radio_coex.h.
# ieee802154_set_txrx_pti is the driver's own, called between its own files, and
# is wrapped to raise the send phase's coexistence priority; radio_coex.c takes
# its declaration from the driver's private header.
function(zbc_wrap_radio_coex radio_coex_c)
    foreach(zbc_sym esp_ieee802154_receive_done esp_ieee802154_transmit_done
                    esp_ieee802154_transmit_failed ieee802154_set_txrx_pti)
        target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${zbc_sym}")
    endforeach()
    idf_component_get_property(zbc_i154_dir ieee802154 COMPONENT_DIR)
    set_source_files_properties("${radio_coex_c}" PROPERTIES
        INCLUDE_DIRECTORIES "${zbc_i154_dir}/private_include")
endfunction()

# The UI is embedded gzipped and served with Content-Encoding: gzip - about a
# quarter of its size. The source stays plain HTML; this is the only build step
# it has.
#
# zopfli writes an ordinary gzip stream about 3.4 % smaller than gzip -9, in
# about a second. Brotli would save 14 %, but browsers accept it only over HTTPS
# and this page is plain HTTP. More iterations than the default 15 gain under
# 50 bytes. zopfli puts no name or timestamp in the header, so the image is
# reproducible.
#
# zbc_embed_page([source]): www/index.html by default; another page (the
# updater's) is embedded as <its file name>.gz, its symbols named from that.
function(zbc_embed_page)
    find_program(ZOPFLI zopfli REQUIRED)
    if(ARGC GREATER 0)
        set(src "${CMAKE_CURRENT_SOURCE_DIR}/${ARGV0}")
    else()
        set(src "${CMAKE_CURRENT_SOURCE_DIR}/www/index.html")
    endif()
    get_filename_component(name "${src}" NAME)
    string(MAKE_C_IDENTIFIER "${name}_gz" target)
    set(page_gz "${CMAKE_CURRENT_BINARY_DIR}/${name}.gz")
    add_custom_command(
        OUTPUT "${page_gz}"
        COMMAND sh -c "\"$0\" -c \"$1\" > \"$2\"" "${ZOPFLI}" "${src}" "${page_gz}"
        DEPENDS "${src}"
        VERBATIM)
    add_custom_target(${target} DEPENDS "${page_gz}")
    add_dependencies(${COMPONENT_LIB} ${target})
    target_add_binary_data(${COMPONENT_LIB} "${page_gz}" BINARY)
endfunction()

# This build's full partition table (cmake/zbc_updater.cmake generates it for the
# flash targets). The firmware only trusts an updater that carries this table
# or the one on flash - see ota_updater_problem in ota.c.
#
# GENERATED has to be said here: target_add_binary_data makes the file a source
# of this directory, and under cmake_minimum_required(3.16) (CMP0118 OLD) the
# root's custom command that makes it is not seen from here. Without it a build
# directory where the file does not exist yet - a fresh clone, CI, a fullclean -
# stops at CMake's generate step with "Cannot find source file".
function(zbc_embed_full_table)
    idf_build_get_property(build_dir BUILD_DIR)
    set_source_files_properties("${build_dir}/partition_table/partition-table-full.bin" PROPERTIES GENERATED TRUE)
    target_add_binary_data(${COMPONENT_LIB} "${build_dir}/partition_table/partition-table-full.bin" BINARY
                           DEPENDS partition_table_full)
    add_dependencies(${COMPONENT_LIB} partition_table_full)
endfunction()

# partitions-next.csv as a binary table, for the coordinator alone - see there.
# Made with the options cmake/zbc_updater.cmake makes the full table with.
function(zbc_embed_next_table)
    idf_build_get_property(build_dir BUILD_DIR)
    idf_build_get_property(idf_path IDF_PATH)
    idf_build_get_property(python PYTHON)
    set(csv "${CMAKE_CURRENT_SOURCE_DIR}/../partitions-next.csv")
    set(bin "${build_dir}/partition_table/partition-table-next.bin")
    if(CONFIG_PARTITION_TABLE_MD5)
        set(md5_opt "")
    else()
        set(md5_opt "--disable-md5sum")
    endif()
    add_custom_command(OUTPUT "${bin}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${build_dir}/partition_table"
        COMMAND ${python} "${idf_path}/components/partition_table/gen_esp32part.py" -q
                --offset ${CONFIG_PARTITION_TABLE_OFFSET}
                --primary-bootloader-offset ${CONFIG_BOOTLOADER_OFFSET_IN_FLASH}
                ${md5_opt} --flash-size ${CONFIG_ESPTOOLPY_FLASHSIZE}
                -- "${csv}" "${bin}"
        DEPENDS "${csv}"
        VERBATIM)
    add_custom_target(partition_table_next DEPENDS "${bin}")
    add_dependencies(${COMPONENT_LIB} partition_table_next)
    target_add_binary_data(${COMPONENT_LIB} "${bin}" BINARY DEPENDS partition_table_next)
endfunction()

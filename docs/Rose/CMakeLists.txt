

add_subdirectory(Tutorial)

find_program(DOXYGEN_EXECUTABLE NAMES doxygen OPTIONAL)

if(DOXYGEN_EXECUTABLE)
  message(STATUS "Found Doxygen: ${DOXYGEN_EXECUTABLE}")

  option(ENABLE_DOXYGEN_DEVELOPER_DOCS "Produce documentation for private, internal library components" OFF)

  #Various Doxygen settings
  if(ENABLE_DOXYGEN_DEVELOPER_DOCS)
    set(DOXYGEN_EXTRACT_ALL "YES")
    set(DOXYGEN_EXTRACT_PRIVATE "YES")
    set(DOXYGEN_EXTRACT_STATIC "YES")
    set(DOXYGEN_INTERNAL_DOCS "YES")
    set(DOXYGEN_HIDE_UNDOC_MEMBERS "NO")
    set(DOXYGEN_HIDE_UNDOC_CLASSES "NO")
    set(DOXYGEN_HIDE_FRIEND_COMPOUNDS "NO")
    set(DOXYGEN_ENABLED_SECTIONS "documentDevelopmentVersionUsingDoxygen")
  else()
    set(DOXYGEN_EXTRACT_ALL "NO")
    set(DOXYGEN_EXTRACT_PRIVATE "NO")
    set(DOXYGEN_EXTRACT_STATIC "NO")
    set(DOXYGEN_INTERNAL_DOCS "NO")
    set(DOXYGEN_HIDE_UNDOC_MEMBERS "NO")
    set(DOXYGEN_HIDE_UNDOC_CLASSES "NO")
    set(DOXYGEN_HIDE_FRIEND_COMPOUNDS "YES")
    set(DOXYGEN_ENABLED_SECTIONS "documentUserVersionUsingDoxygen")
  endif()

  #Configure rose.cfg
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/rose.cfg.in"
    "${CMAKE_CURRENT_BINARY_DIR}/rose.cfg"
    @ONLY
  )

  #Add a target to build the doxygen docs
  add_custom_command(
      OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/ROSE_WebPages"
      COMMAND "${DOXYGEN_EXECUTABLE}" "${CMAKE_CURRENT_BINARY_DIR}/rose.cfg"
      DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/rose.cfg"
      WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
      COMMENT "Generating Doxygen documentation"
  )

  add_custom_target(doxygen_docs
      DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/ROSE_WebPages"
  )
else()
  message(STATUS "Doxygen not found.")
endif()

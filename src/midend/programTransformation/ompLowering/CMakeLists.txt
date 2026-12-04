########### header files to be installed ###############
set(OMPLOWERING_HEADERS OmpSupport.h omp_lowering.h libgomp_g.h libompc.h libxompf.h libxomp.h)

# OmpSupport.h fails on windows, so we remove it in that case 
if(WIN32)
  list(REMOVE_ITEM ${OMPLOWERING_HEADERS} OmpSupport.h)
endif()

if(WITH_GOMP_OPENMP_LIB)
  add_library(ompLowering STATIC
      omp_lowering.cpp
      omp_lowering.h
  )

  add_dependencies(ompLowering rosetta_generated)
  target_link_libraries(ompLowering PRIVATE OpenMP::OpenMP_CXX)

  target_include_directories(ompLowering
      PRIVATE
          ${ROSE_INCLUDES}
  )

  add_library(xomp STATIC
      xomp.c
      run_me_callers.inc
      run_me_defs.inc
      run_me_callers2.inc
      run_me_task_defs.inc
  )

  target_include_directories(xomp
      PRIVATE
          ${ROSE_INCLUDES}
  )

  target_compile_definitions(xomp PRIVATE USE_ROSE_GOMP_OPENMP_LIBRARY)

  # Headers installed by Automake's include_HEADERS
  include(GNUInstallDirs)

  install(TARGETS xomp ompLowering
      ARCHIVE DESTINATION ${LIB_INSTALL_DIR}
      LIBRARY DESTINATION ${LIB_INSTALL_DIR}
      RUNTIME DESTINATION ${BIN_INSTALL_DIR}
  )
endif()

install(FILES ${OMPLOWERING_HEADERS}
        DESTINATION ${INCLUDE_INSTALL_DIR})

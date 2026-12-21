# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# The language packages over the C API (docs/sql-capi-design.md, F2..F4), each
# built into ${CMAKE_BINARY_DIR}/bindings/<language>, ready to install from.
# The modules carry their own libstdc++ (the host process has its own, maybe
# older: node's, the JVM's); only their entry points are exported.

set(MEMORIA_BINDINGS_DIR ${CMAKE_BINARY_DIR}/bindings)

# Python: memoria_sql, a DB-API module, and its extension memoria_sql._native.
find_package(Python3 COMPONENTS Development.Module)
if (Python3_Development.Module_FOUND)
  Python3_add_library(memoria_sql_python MODULE WITH_SOABI python/native.cpp)
  target_link_libraries(memoria_sql_python PRIVATE MemoriaSqlC)
  target_link_options(memoria_sql_python PRIVATE -static-libstdc++ -Wl,--exclude-libs,ALL)
  set_target_properties(memoria_sql_python PROPERTIES OUTPUT_NAME _native
    LIBRARY_OUTPUT_DIRECTORY ${MEMORIA_BINDINGS_DIR}/python/memoria_sql)
  configure_file(python/memoria_sql/__init__.py ${MEMORIA_BINDINGS_DIR}/python/memoria_sql/__init__.py COPYONLY)
else()
  message(STATUS "memoria_sql for Python: not built (no Python 3 development files)")
endif()

# Node: memoria-sql, index.js and its N-API addon memoria_sql.node.
find_path(MEMORIA_NODE_API_INCLUDE node_api.h PATHS /usr/include/node /usr/local/include/node)
if (MEMORIA_NODE_API_INCLUDE)
  add_library(memoria_sql_node MODULE node/native.cpp)
  target_include_directories(memoria_sql_node PRIVATE ${MEMORIA_NODE_API_INCLUDE})
  target_link_libraries(memoria_sql_node PRIVATE MemoriaSqlC)
  target_link_options(memoria_sql_node PRIVATE -static-libstdc++ -Wl,--exclude-libs,ALL)
  set_target_properties(memoria_sql_node PROPERTIES PREFIX "" OUTPUT_NAME memoria_sql SUFFIX ".node"
    LIBRARY_OUTPUT_DIRECTORY ${MEMORIA_BINDINGS_DIR}/node)
  configure_file(node/index.js ${MEMORIA_BINDINGS_DIR}/node/index.js COPYONLY)
  configure_file(node/package.json ${MEMORIA_BINDINGS_DIR}/node/package.json COPYONLY)
else()
  message(STATUS "memoria-sql for Node: not built (no node_api.h)")
endif()

# Java: memoria-sql.jar, a JDBC driver over the FFM API (Java 22+), libmsql.so
# beside it.
# The JDK of the `java` that runs programs (the FFM API is final in 22).
find_program(MEMORIA_JAVA java)
if (MEMORIA_JAVA)
  get_filename_component(memoria_java_bin ${MEMORIA_JAVA} REALPATH)
  get_filename_component(memoria_java_bin ${memoria_java_bin} DIRECTORY)
  find_program(MEMORIA_JDK_JAVAC javac HINTS ${memoria_java_bin} NO_DEFAULT_PATH)
  find_program(MEMORIA_JDK_JAR jar HINTS ${memoria_java_bin} NO_DEFAULT_PATH)
endif()
if (MEMORIA_JDK_JAVAC)
  execute_process(COMMAND ${MEMORIA_JDK_JAVAC} -version OUTPUT_VARIABLE memoria_javac_version ERROR_VARIABLE memoria_javac_version)
  string(REGEX MATCH "[0-9]+" memoria_javac_major "${memoria_javac_version}")
  if (memoria_javac_major LESS 22)
    set(MEMORIA_JDK_JAVAC "")
  endif()
endif()
if (MEMORIA_JDK_JAVAC AND MEMORIA_JDK_JAR)
  file(GLOB_RECURSE MEMORIA_JAVA_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/java/src/*.java)
  set(java_out ${MEMORIA_BINDINGS_DIR}/java)
  add_custom_command(OUTPUT ${java_out}/memoria-sql.jar
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${java_out}/classes
    COMMAND ${MEMORIA_JDK_JAVAC} --release 22 -Xlint:all,-serial,-restricted -d ${java_out}/classes ${MEMORIA_JAVA_SOURCES}
    COMMAND ${MEMORIA_JDK_JAR} --create --file ${java_out}/memoria-sql.jar -C ${java_out}/classes . -C ${CMAKE_CURRENT_SOURCE_DIR}/java/resources .
    COMMAND ${CMAKE_COMMAND} -E create_symlink $<TARGET_FILE:MemoriaSqlC> ${java_out}/$<TARGET_FILE_NAME:MemoriaSqlC>
    DEPENDS ${MEMORIA_JAVA_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/java/resources/META-INF/services/java.sql.Driver MemoriaSqlC
    COMMENT "Building memoria-sql.jar")
  add_custom_target(memoria_sql_java ALL DEPENDS ${java_out}/memoria-sql.jar)
else()
  message(STATUS "memoria-sql for Java: not built (no javac 22+ beside java)")
endif()

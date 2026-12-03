
# Add compilation units of the application
set(KMEANS_SOURCES src/app/kmeans/kmeans_job.cpp src/app/kmeans/kmeans_reader.cpp src/app/kmeans/kmeans_utils.cpp)

# Add these sources to Mallob's base sources
set(MALLOB_COREPLUSCOMM_SOURCES ${MALLOB_COREPLUSCOMM_SOURCES} ${KMEANS_SOURCES} CACHE INTERNAL "")

# Done!

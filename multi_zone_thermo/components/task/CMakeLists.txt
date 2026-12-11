idf_component_register(SRCS "task.c" "task_store.c" "task_sched.c" "arb.c" "task_lock.c"
                       INCLUDE_DIRS "include"
                       REQUIRES zone_ctrl scheduler temp_sensors sht4x
                                freertos nvs_flash cjson esp_timer)

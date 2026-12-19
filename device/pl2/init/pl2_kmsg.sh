#!/system/bin/sh
LOG=/mnt/pl2_log/kmsg_44.log
/system/bin/dmesg > "$LOG"
sync
exec /system/bin/cat /proc/kmsg >> "$LOG"

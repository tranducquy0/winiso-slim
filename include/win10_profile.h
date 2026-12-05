#ifndef WIN10_PROFILE_H
#define WIN10_PROFILE_H

int win10_profile_apply(const char *wim_path, const char *work_dir, int basic_mode,
                        const char *advanced_hive, const char *advanced_reg);

#endif

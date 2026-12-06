#ifndef BUNDLE_H
#define BUNDLE_H

int bundle_stage_drivers(const char *driver_dir, const char *stage_parent);
int bundle_stage_software(const char *software_dir, const char *install_list,
                          const char *stage_parent);
int bundle_stage_cleanup(const char *stage_parent);

#endif

#ifndef WINISO_UDF_IMAGE_H
#define WINISO_UDF_IMAGE_H

int udf_image_available(void);
int udf_image_probe(const char *image);
int udf_image_extract_file(const char *image, const char *source_path,
                           const char *destination);
int udf_image_extract_tree(const char *image, const char *destination);

#endif

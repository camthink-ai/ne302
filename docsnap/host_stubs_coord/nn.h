#ifndef STUB_NN_H
#define STUB_NN_H
typedef enum { PP_TYPE_NONE = 0, PP_TYPE_OD, PP_TYPE_MPE, PP_TYPE_SEG,
  PP_TYPE_CLASS, PP_TYPE_PD, PP_TYPE_SPE, PP_TYPE_ISEG, PP_TYPE_SSEG } pp_type_t;
typedef struct { float x, y, width, height, conf; char *class_name; } od_detect_t;
typedef struct {
    float x, y, width, height, conf;
    char *class_name;
    struct { float x, y, conf; } keypoints[33];
    uint32_t nb_keypoints;
    char **keypoint_names;
    uint8_t num_connections;
    uint8_t *keypoint_connections;
} mpe_detect_t;
typedef struct { uint8_t nb_detect; od_detect_t *detects; } nn_od_t;
typedef struct { uint8_t nb_detect; mpe_detect_t *detects; } nn_mpe_t;
typedef struct { int is_valid; pp_type_t type; nn_od_t od; nn_mpe_t mpe; } nn_result_t;
#endif

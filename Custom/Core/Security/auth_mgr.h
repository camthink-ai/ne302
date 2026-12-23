/**
 * @file auth_mgr.h
 * @brief Authentication Manager Header
 * @details Simple single admin authentication system for AI Camera
 */

#ifndef AUTH_MGR_H
#define AUTH_MGR_H

#include "aicam_types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== Constants ==================== */

#define AUTH_MAX_PASSWORD_LEN       64      // Maximum password length  
#define AUTH_MAX_SESSIONS          4       // Maximum concurrent sessions
#define AUTH_SESSION_TIMEOUT_MS    (30 * 60 * 1000)  // 30 minutes session timeout
#define AUTH_PASSWORD_HASH_LEN     32      // Password hash length
#define AUTH_MGR_MAGIC_NUMBER       0xABCDEF01
#define AUTH_ADMIN_USERNAME         "admin"
#define AUTH_SESSION_ID_MIN         1000
#define AUTH_SESSION_ID_MAX         9999

/* ==================== Types and Enums ==================== */

/**
 * @brief Authentication result codes
 */
typedef enum {
    AUTH_RESULT_SUCCESS = 0,           // Authentication successful
    AUTH_RESULT_INVALID_CREDENTIALS,   // Invalid username or password
    AUTH_RESULT_SESSION_EXPIRED,       // Session has expired
    AUTH_RESULT_SESSION_NOT_FOUND,     // Session not found
    AUTH_RESULT_MAX_SESSIONS_REACHED,  // Maximum sessions reached
    AUTH_RESULT_INVALID_PARAM,         // Invalid parameter
    AUTH_RESULT_INTERNAL_ERROR         // Internal error
} auth_result_t;

/**
 * @brief Authentication session information
 */
typedef struct {
    uint32_t session_id;                               // Unique session ID
    uint64_t login_time;                               // Login timestamp
    uint64_t last_activity;                            // Last activity timestamp
    uint64_t expires_at;                               // Session expiration time
    aicam_bool_t is_active;                            // Session active status
} auth_session_t;

/* ==================== Configuration Macros ==================== */

#define AUTH_MGR_CONFIG_DEFAULT() \
    { \
        .session_timeout_ms = AUTH_SESSION_TIMEOUT_MS, \
        .enable_session_timeout = AICAM_TRUE, \
        .admin_password = "hicamthink" \
    }

/* ==================== Public API Functions ==================== */

/**
 * @brief Initialize authentication manager
 * @param config Configuration parameters (NULL for default)
 * @return aicam_result_t Operation result
 */
aicam_result_t auth_mgr_init();

/**
 * @brief Deinitialize authentication manager
 * @return aicam_result_t Operation result
 */
aicam_result_t auth_mgr_deinit(void);

/**
 * @brief Verify password
 * @param password Password string
 * @return aicam_bool_t Result
 */
aicam_bool_t auth_mgr_verify_password(const char *password);

/**
 * @brief Admin login with username and password
 * @param username Username string (must be "admin")
 * @param password Password string
 * @param session_id Output session ID
 * @return auth_result_t Authentication result
 */
auth_result_t auth_mgr_login(const char *username, 
                            const char *password,
                            uint32_t *session_id);

/**
 * @brief Admin logout
 * @param session_id Session ID to logout
 * @return auth_result_t Operation result
 */
auth_result_t auth_mgr_logout(uint32_t session_id);

/**
 * @brief Validate session
 * @param session_id Session ID to validate
 * @param session Output session information (optional)
 * @return auth_result_t Validation result
 */
auth_result_t auth_mgr_validate_session(uint32_t session_id, auth_session_t *session);

/**
 * @brief Change admin password
 * @param session_id Valid session ID
 * @param old_password Current password
 * @param new_password New password
 * @return auth_result_t Operation result
 */
auth_result_t auth_mgr_change_password(const char *password);

/**
 * @brief Get admin password
 * @param password_buffer Output buffer for password
 * @param buffer_size Size of password buffer
 * @return auth_result_t Operation result
 */
auth_result_t auth_mgr_get_password(char *password_buffer, size_t buffer_size);

/**
 * @brief Apply updated auth settings (password and session timeout) live in memory
 * @param admin_password New admin password (NULL or empty to keep current)
 * @param session_timeout_ms Session timeout in milliseconds
 * @param enable_session_timeout Enable session timeout
 * @return auth_result_t Operation result
 */
auth_result_t auth_mgr_apply_config(const char *admin_password,
                                    uint32_t session_timeout_ms,
                                    aicam_bool_t enable_session_timeout);

/* ==================== Utility Functions ==================== */

/**
 * @brief Convert auth_result_t to string
 * @param result Authentication result code
 * @return const char* Result description string
 */
const char* auth_result_to_string(auth_result_t result);

#ifdef __cplusplus
}
#endif

#endif // AUTH_MGR_H 

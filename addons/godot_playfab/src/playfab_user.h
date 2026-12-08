#ifndef GODOT_PLAYFAB_USER_H
#define GODOT_PLAYFAB_USER_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>

#include <XUser.h>
#include <playfab/core/PFEntity.h>
#include <playfab/core/PFLocalUser.h>

#ifdef CONNECT_DEFERRED
#undef CONNECT_DEFERRED
#endif

namespace godot {

class PlayFabUser : public RefCounted {
    GDCLASS(PlayFabUser, RefCounted);

    XUserLocalId m_local_id = {};
    String m_custom_id;
    String m_entity_id;
    String m_entity_type;
    PFEntityHandle m_entity_handle = nullptr;
    PFLocalUserHandle m_local_user_handle = nullptr;

    HRESULT populate_from_user_handle(XUserHandle p_user_handle);
    HRESULT populate_from_entity_handle(PFEntityHandle p_entity_handle);

protected:
    static void _bind_methods();

public:
    PlayFabUser();
    ~PlayFabUser();

#ifdef GODOT_PLAYFAB_TEST_HOOKS
    void _test_set_entity_key(const Dictionary &p_entity_key);
#endif

    uint64_t get_local_id() const;
    String get_custom_id() const;
    String get_entity_id() const;
    Dictionary get_entity_key() const;
    bool has_local_user_handle() const;

    HRESULT adopt_session(XUserHandle p_user_handle, PFEntityHandle p_entity_handle, PFServiceConfigHandle p_service_config_handle);
    HRESULT adopt_custom_id_session(const String &p_custom_id, PFEntityHandle p_entity_handle);
    HRESULT adopt_entity_session(PFEntityHandle p_entity_handle);
    bool matches_local_id(XUserLocalId p_local_id) const;
    bool matches_custom_id(const String &p_custom_id) const;
    bool matches_entity_id(const String &p_entity_id) const;
    PFEntityHandle get_entity_handle() const;
    HRESULT duplicate_local_user_handle(PFLocalUserHandle *r_local_user_handle) const;
    void clear();
};

} // namespace godot

#endif // GODOT_PLAYFAB_USER_H

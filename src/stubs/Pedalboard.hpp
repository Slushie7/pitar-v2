#pragma once
#include <string>
#include <vector>

namespace pipedal
{
#define GETTER_SETTER_REF(name)                                                                    \
    const decltype(name##_)& name() const                                                          \
    {                                                                                              \
        return name##_;                                                                            \
    }                                                                                              \
    void name(const decltype(name##_)& value)                                                      \
    {                                                                                              \
        name##_ = value;                                                                           \
    }

#define GETTER_SETTER_VEC(name)                                                                    \
    decltype(name##_)& name()                                                                      \
    {                                                                                              \
        return name##_;                                                                            \
    }                                                                                              \
    const decltype(name##_)& name() const                                                          \
    {                                                                                              \
        return name##_;                                                                            \
    }                                                                                              \
    void name(decltype(name##_)&& value)                                                           \
    {                                                                                              \
        this->name##_ = std::move(value);                                                          \
    }                                                                                              \
    void name(const decltype(name##_)& value)                                                      \
    {                                                                                              \
        this->name##_ = value;                                                                     \
    }

#define GETTER_SETTER(name)                                                                        \
    decltype(name##_) name() const                                                                 \
    {                                                                                              \
        return name##_;                                                                            \
    }                                                                                              \
    void name(decltype(name##_) value)                                                             \
    {                                                                                              \
        name##_ = value;                                                                           \
    }

    class ControlValue
    {
    private:
        std::string key_;
        float value_;

    public:
        ControlValue()
        {
        }
        ControlValue(const char* key, float value) : key_(key), value_(value)
        {
        }
        ControlValue(const std::string& key, float value) : key_(key), value_(value)
        {
        }
        GETTER_SETTER_REF(key)
        GETTER_SETTER_REF(value)
    };

    class PedalboardItem
    {
    public:
        int64_t instanceId_ = 0;
        std::string uri_;
        std::string pluginName_;
        bool isEnabled_ = true;
        std::vector<ControlValue> controlValues_;

        GETTER_SETTER(instanceId)
        GETTER_SETTER_REF(uri)
        GETTER_SETTER_REF(pluginName)
        GETTER_SETTER(isEnabled)
        GETTER_SETTER_VEC(controlValues)
    };

    class Pedalboard
    {
    private:
        std::string name_;
        float input_volume_db_;
        std::vector<PedalboardItem> items_;

    public:
        Pedalboard(std::string Name);
        GETTER_SETTER_REF(name)
        GETTER_SETTER(input_volume_db)
        std::vector<PedalboardItem*> GetAllPlugins();
    };

#undef GETTER_SETTER_REF
#undef GETTER_SETTER_VEC
#undef GETTER_SETTER

} // namespace pipedal

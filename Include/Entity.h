#pragma once
#include <unordered_map>
#include <typeindex>
#include <memory>
#include <stdexcept>
#include <type_traits>

class Component;

class Entity {
public:
    template<typename T, typename... Args>
    // Constructs and owns one component of type T for this entity.
    // T must derive from Component; duplicate component types throw.
    T& AddComponent(Args&&... args)
    {
        static_assert(std::is_base_of_v<Component, T>, "T must derive from Component");
        if (components.find(typeid(T)) != components.end())
            throw std::runtime_error("Component already exists!");

        auto up = std::make_unique<T>(std::forward<Args>(args)...);
        T& ref = *up;
        components[typeid(T)] = std::move(up);
        return ref;
    }

    template<typename T>
    // Returns the owned component of type T, or nullptr when it is absent.
    T* GetComponent()
    {
        auto it = components.find(typeid(T));
        if (it != components.end())
            return static_cast<T*>(it->second.get());
        return nullptr;
    }

    template<typename T>
    // Removes the component of type T if present; ownership is destroyed here.
    void RemoveComponent()
    {
        components.erase(typeid(T));
    }

private:
    std::unordered_map<std::type_index, std::unique_ptr<Component>> components;
};

class Component {
public:
    virtual ~Component() = default;
};

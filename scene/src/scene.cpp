#include <openrts/scene/components.hpp>
#include <openrts/scene/scene.hpp>

#include <algorithm>
#include <stdexcept>

namespace openrts::scene {

void describe(reflect::Type<Transform>& type) {
    type.name("Transform");
    type.field("position", &Transform::position, {.label = "Position", .unit = "m"});
    type.field("rotation", &Transform::rotation, {.label = "Rotation"});
    type.field("scale", &Transform::scale, {.label = "Scale"});
}

void describe(reflect::Type<Model>& type) {
    type.name("Model");
    type.field("file", &Model::file, {.label = "Model file", .asset = "model"});
}

void describe(reflect::Type<Light>& type) {
    type.name("Light");
    type.field("colour", &Light::colour, {.label = "Colour", .min = 0.0, .colour = true});
    type.field("intensity", &Light::intensity, {.label = "Intensity", .min = 0.0});
    type.field("range", &Light::range, {.label = "Reach", .unit = "m", .min = 0.0});
    type.field("half_angle", &Light::half_angle, {.label = "Half angle", .unit = "°", .min = 0.0, .max = 90.0});
    type.choice("kind", &Light::kind, {{LightKind::cone, "cone"}, {LightKind::sphere, "sphere"}}, {.label = "Kind"});
}

void describe(reflect::Type<MstsLink>& type) {
    type.name("MstsLink");
    type.field("tile_x", &MstsLink::tile_x, {.label = "Tile X"});
    type.field("tile_z", &MstsLink::tile_z, {.label = "Tile Z"});
    type.field("uid", &MstsLink::uid, {.label = "UiD"});
}

void register_scene_components(Registry& registry) {
    registry.add<Transform>();
    registry.add<Model>();
    registry.add<Light>();
    registry.add<MstsLink>();
}

const reflect::TypeInfo& Unknown::type() const noexcept {
    static const reflect::TypeInfo none;
    return none;
}

// Object

Object::Object(Scene& scene, const ObjectId id) : scene_(&scene), id_(id) {
    auto transform = std::make_unique<Transform>();
    transform_ = transform.get();
    transform->object_ = this;
    components_.push_back(std::move(transform));
}

Component* Object::find(const std::string_view type_name) const noexcept {
    for (const auto& component : components_) {
        if (component->type_name() == type_name) return component.get();
    }
    return nullptr;
}

Component& Object::add(std::unique_ptr<Component> component) {
    // One of each known type; unknown ones as they were read.
    if (!component->type().name.empty()) {
        for (const auto& had : components_) {
            if (&had->type() == &component->type()) return *had;
        }
    }
    component->object_ = this;
    components_.push_back(std::move(component));
    return *components_.back();
}

bool Object::remove(const Component& component) {
    if (&component == transform_) return false;
    const auto it = std::find_if(components_.begin(), components_.end(),
                                 [&](const std::unique_ptr<Component>& had) { return had.get() == &component; });
    if (it == components_.end()) return false;
    components_.erase(it);
    return true;
}

// Scene

Scene::Scene() : random_(std::random_device{}()) {}

Scene::~Scene() = default;

ObjectId Scene::new_id() {
    for (;;) {
        const ObjectId id = random_() & max_object_id;
        if (id != 0 && !objects_.contains(id)) return id;
    }
}

Object& Scene::create(std::string name, Object* parent, ObjectId id) {
    if (id == 0) id = new_id();
    if (id > max_object_id) throw std::invalid_argument("scene: an object id past 2^53");
    if (objects_.contains(id)) throw std::invalid_argument("scene: an object id taken");
    if (parent && &parent->scene() != this) throw std::invalid_argument("scene: a parent of another scene");
    auto made = std::unique_ptr<Object>(new Object(*this, id));
    Object& object = *made;
    object.name = std::move(name);
    objects_.emplace(id, std::move(made));
    object.parent_ = parent;
    (parent ? parent->children_ : roots_).push_back(&object);
    return object;
}

void Scene::destroy(Object& object) {
    // The children first, from the last.
    while (!object.children_.empty()) destroy(*object.children_.back());
    auto& siblings = object.parent_ ? object.parent_->children_ : roots_;
    siblings.erase(std::remove(siblings.begin(), siblings.end(), &object), siblings.end());
    objects_.erase(object.id_);
}

bool Scene::set_parent(Object& object, Object* parent) {
    if (&object.scene() != this || (parent && &parent->scene() != this)) return false;
    for (const Object* up = parent; up; up = up->parent_) {
        if (up == &object) return false;
    }
    auto& siblings = object.parent_ ? object.parent_->children_ : roots_;
    siblings.erase(std::remove(siblings.begin(), siblings.end(), &object), siblings.end());
    object.parent_ = parent;
    (parent ? parent->children_ : roots_).push_back(&object);
    return true;
}

Object* Scene::find(const ObjectId id) const noexcept {
    const auto it = objects_.find(id);
    return it == objects_.end() ? nullptr : it->second.get();
}

std::vector<Object*> Scene::ordered() const {
    std::vector<Object*> out;
    out.reserve(objects_.size());
    std::vector<Object*> stack(roots_.rbegin(), roots_.rend());
    while (!stack.empty()) {
        Object* object = stack.back();
        stack.pop_back();
        out.push_back(object);
        const auto children = object->children();
        stack.insert(stack.end(), children.rbegin(), children.rend());
    }
    return out;
}

// Registry

void Registry::add(const reflect::TypeInfo& type, const Make make) {
    for (auto& had : entries_) {
        if (had.type->name == type.name) {
            had = {&type, make};
            return;
        }
    }
    entries_.push_back({&type, make});
}

void Registry::renamed(const std::string_view old_name, const std::string_view name) {
    renamed_.emplace_back(std::string(old_name), std::string(name));
}

const Registry::Entry* Registry::entry(std::string_view name) const noexcept {
    for (const auto& [old_name, now] : renamed_) {
        if (old_name == name) {
            name = now;
            break;
        }
    }
    for (const auto& had : entries_) {
        if (had.type->name == name) return &had;
    }
    return nullptr;
}

const reflect::TypeInfo* Registry::find(const std::string_view name) const noexcept {
    const auto* had = entry(name);
    return had ? had->type : nullptr;
}

std::unique_ptr<Component> Registry::make(const std::string_view name) const {
    const auto* had = entry(name);
    return had ? had->make() : nullptr;
}

std::vector<const reflect::TypeInfo*> Registry::types() const {
    std::vector<const reflect::TypeInfo*> out;
    for (const auto& had : entries_) out.push_back(had.type);
    std::sort(out.begin(), out.end(), [](const auto* a, const auto* b) { return a->name < b->name; });
    return out;
}

} // namespace openrts::scene

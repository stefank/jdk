/*
 * Copyright (c) 2020, 2026, Oracle and/or its affiliates. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 *
 */

#include "memory/allocation.hpp"
#include "memory/universe.hpp"
#include "oops/fieldStreams.inline.hpp"
#include "oops/oop.inline.hpp"
#include "oops/valueKlass.hpp"
#include "oops/weakHandle.inline.hpp"
#include "prims/jvmtiExport.hpp"
#include "prims/jvmtiTagMapTable.hpp"


static unsigned get_value_object_hash(oop holder, int offset, Klass* klass) {
  assert(klass->is_value_klass(), "Must be ValueKlass");
  // For value types, use the klass as a hash code and let the equals match the obj.
  // It might have a long bucket but TBD to improve this if a customer situation arises.
  return (unsigned)((int64_t)klass >> 3);
}

static unsigned get_value_object_hash(const JvmtiHeapwalkObject & obj) {
  assert(obj.is_value(), "Must be value class");
  return get_value_object_hash(obj.holder_or_obj(), obj.offset(), obj.value_klass());
}

bool JvmtiHeapwalkObject::equals(const JvmtiHeapwalkObject& obj1, const JvmtiHeapwalkObject& obj2) {
  if (obj1 == obj2) { // the same oop/offset/value_klass
    return true;
  }

  if (obj1.is_value() && obj1.value_klass() == obj2.value_klass()) {
    // instances of the same value class
    return obj1.value_klass()->equal_value_objects(obj1.holder_or_obj(), obj1.offset(), obj2.holder_or_obj(), obj2.offset());
  }
  return false;
}

JvmtiTagMapKey::JvmtiTagMapKey(const JvmtiHeapwalkObject* obj) : _obj(obj) {
}

JvmtiTagMapKey::JvmtiTagMapKey(const JvmtiTagMapKey& src): _h() {
  if (src._obj != nullptr) {
    // move object into Handle when copying into the table
    assert(!src._obj->is_flat(), "cannot put flat object to JvmtiTagMapKey");
    _is_weak = !src._obj->is_value();

    // obj was read with AS_NO_KEEPALIVE, or equivalent, like during
    // a heap walk.  The object needs to be kept alive when it is published.
    Universe::heap()->keep_alive(src._obj->obj());

    if (_is_weak) {
      _wh = WeakHandle(JvmtiExport::weak_tag_storage(), src._obj->obj());
    } else {
      _h = OopHandle(JvmtiExport::jvmti_oop_storage(), src._obj->obj());
    }
  } else {
    // resizing needs to create a copy.
    _is_weak = src._is_weak;
    if (_is_weak) {
      _wh = src._wh;
    } else {
      _h = src._h;
    }
  }
  // obj is always null after a copy.
  _obj = nullptr;
}

void JvmtiTagMapKey::release_handle() {
  if (_is_weak) {
    _wh.release(JvmtiExport::weak_tag_storage());
  } else {
    _h.release(JvmtiExport::jvmti_oop_storage());
  }
}

JvmtiHeapwalkObject JvmtiTagMapKey::heapwalk_object() const {
  if (_obj != nullptr) {
    return JvmtiHeapwalkObject(_obj->holder_or_obj(), _obj->offset(), _obj->value_klass(), _obj->optional_flat_layout());
  }
  oop obj = object_no_keepalive();
  if (obj == nullptr) {
    // The object was deleted by CG while tag still exists
    return JvmtiHeapwalkObject();
  }
  return JvmtiHeapwalkObject(obj);
}

oop JvmtiTagMapKey::object() const {
  assert(_obj == nullptr, "Must have a handle and not object");
  return _is_weak ? _wh.resolve() : _h.resolve();
}

oop JvmtiTagMapKey::object_no_keepalive() const {
  assert(_obj == nullptr, "Must have a handle and not object");
  return _is_weak ? _wh.peek() : _h.peek();
}

unsigned JvmtiTagMapKey::get_hash(const JvmtiTagMapKey& entry) {
  const JvmtiHeapwalkObject* obj = entry._obj;
  assert(obj != nullptr, "must lookup obj to hash");
  if (obj->is_value()) {
    return get_value_object_hash(*obj);
  } else {
    return (unsigned)obj->obj()->identity_hash();
  }
}

bool JvmtiTagMapKey::equals(const JvmtiTagMapKey& lhs, const JvmtiTagMapKey& rhs) {
  JvmtiHeapwalkObject lhs_obj = lhs.heapwalk_object();
  JvmtiHeapwalkObject rhs_obj = rhs.heapwalk_object();
  return JvmtiHeapwalkObject::equals(lhs_obj, rhs_obj);
}

static const int INITIAL_TABLE_SIZE = 1007;
static const int MAX_TABLE_SIZE     = 0x3fffffff;

JvmtiTagMapTable::JvmtiTagMapTable() : _table(INITIAL_TABLE_SIZE, MAX_TABLE_SIZE) {}

void JvmtiTagMapTable::clear() {
  struct RemoveAll {
    bool do_entry(JvmtiTagMapKey& entry, const jlong& tag) {
      entry.release_handle();
      return true;
    }
  } remove_all;
  // The unlink method of ResourceHashTable gets a pointer to a type whose 'do_entry(K,V)' method is callled
  // while iterating over all the elements of the table. If the do_entry() method returns true the element
  // will be removed.
  // In this case, we always return true from do_entry to clear all the elements.
  _table.unlink(&remove_all);

  assert(_table.number_of_entries() == 0, "should have removed all entries");
}

JvmtiTagMapTable::~JvmtiTagMapTable() {
  clear();
}

jlong* JvmtiTagMapTable::lookup(const JvmtiHeapwalkObject& obj) const {
  if (is_empty()) {
    return nullptr;
  }

  if (!obj.is_value() && !obj.obj()->has_identity_hash()) {
    // Objects in the table all have a hashcode, unless value types.
    return nullptr;
  }
  JvmtiTagMapKey entry(&obj);
  jlong* found = _table.get(entry);
  return found;
}


jlong JvmtiTagMapTable::find(const JvmtiHeapwalkObject& obj) const {
  jlong* found = lookup(obj);
  return found == nullptr ? 0 : *found;
}

void JvmtiTagMapTable::add(const JvmtiHeapwalkObject& obj, jlong tag) {
  assert(!obj.is_flat(), "Cannot add flat object to JvmtiTagMapTable");
  JvmtiTagMapKey new_entry(&obj);
  bool is_added;
  if (!obj.is_value() && !obj.obj()->has_identity_hash()) {
    // Can't be in the table so add it fast.
    is_added = _table.put_when_absent(new_entry, tag);
  } else {
    jlong* value = _table.put_if_absent(new_entry, tag, &is_added);
    *value = tag; // assign the new tag
  }
}

bool JvmtiTagMapTable::update(const JvmtiHeapwalkObject& obj, jlong tag) {
  jlong* found = lookup(obj);
  if (found == nullptr) {
    return false;
  }
  *found = tag;
  return true;
}

bool JvmtiTagMapTable::remove(const JvmtiHeapwalkObject& obj) {
  JvmtiTagMapKey entry(&obj);
  auto clean = [](JvmtiTagMapKey & entry, jlong tag) {
    entry.release_handle();
  };
  return _table.remove(entry, clean);
}

void JvmtiTagMapTable::entry_iterate(JvmtiTagMapKeyClosure* closure) {
  _table.iterate(closure);
}

void JvmtiTagMapTable::remove_dead_entries(GrowableArray<jlong>* objects) {
  struct IsDead {
    GrowableArray<jlong>* _objects;
    IsDead(GrowableArray<jlong>* objects) : _objects(objects) {}
    bool do_entry(JvmtiTagMapKey& entry, jlong tag) {
      if (entry.object_no_keepalive() == nullptr) {
        if (_objects != nullptr) {
          _objects->append(tag);
        }
        entry.release_handle();
        return true;
      }
      return false;;
    }
  } is_dead(objects);
  _table.unlink(&is_dead);
}

JvmtiValueTagMapKey::JvmtiValueTagMapKey(const JvmtiHeapwalkObject& obj)
  : _holder(obj.holder_or_obj()), _offset(obj.offset()), _value_klass(obj.value_klass()), _optional_flat_layout(obj.optional_flat_layout()) {}

OopHandle JvmtiValueTagMapKey::create_holder_oop_handle() const {
  // move object into Handle when copying into the table
  if (_holder != nullptr) {
    // Holder object was read with AS_NO_KEEPALIVE. Needs to be kept alive when it is published.
    Universe::heap()->keep_alive(_holder);
    return OopHandle(JvmtiExport::jvmti_oop_storage(), _holder);
  } else {
    // resizing needs to create a copy.
    return _h;
  }
}

JvmtiValueTagMapKey::JvmtiValueTagMapKey(const JvmtiValueTagMapKey& src)
  : // move object into Handle when copying into the table
    _h(src.create_holder_oop_handle()),
    // holder object is always null after a copy.
    _holder(nullptr),
    _offset(src._offset),
    _value_klass(src._value_klass),
    _optional_flat_layout(src._optional_flat_layout) {
  assert(_optional_flat_layout.is_flat(), "We should ever only copy flat values");
}

JvmtiHeapwalkObject JvmtiValueTagMapKey::heapwalk_object() const {
  return JvmtiHeapwalkObject(_holder != nullptr ? _holder : holder_no_keepalive(), _offset, _value_klass, _optional_flat_layout);
}

oop JvmtiValueTagMapKey::holder() const {
  assert(_holder == nullptr, "Must have a handle and not object");
  return _h.resolve();
}

oop JvmtiValueTagMapKey::holder_no_keepalive() const {
  assert(_holder == nullptr, "Must have a handle and not object");
  return _h.peek();

}

void JvmtiValueTagMapKey::release_handle() {
  _h.release(JvmtiExport::jvmti_oop_storage());
}

unsigned JvmtiValueTagMapKey::get_hash(const JvmtiValueTagMapKey& entry) {
  return get_value_object_hash(entry._holder, entry._offset, entry._value_klass);
}

bool JvmtiValueTagMapKey::equals(const JvmtiValueTagMapKey& lhs, const JvmtiValueTagMapKey& rhs) {
  if (lhs._value_klass == rhs._value_klass) {
    oop lhs_obj = lhs._holder != nullptr ? lhs._holder : lhs._h.peek();
    oop rhs_obj = rhs._holder != nullptr ? rhs._holder : rhs._h.peek();
    return lhs._value_klass->equal_value_objects(lhs_obj, lhs._offset, rhs_obj, rhs._offset);
  }
  return false;
}

JvmtiFlatTagMapTable::JvmtiFlatTagMapTable(): _table(INITIAL_TABLE_SIZE, MAX_TABLE_SIZE) {}

JvmtiFlatTagMapTable::~JvmtiFlatTagMapTable() {
  clear();
}

jlong JvmtiFlatTagMapTable::find(const JvmtiHeapwalkObject& obj) const {
  if (is_empty()) {
    return 0;
  }

  JvmtiValueTagMapKey entry(obj);
  jlong* found = _table.get(entry);
  return found == nullptr ? 0 : *found;
}

void JvmtiFlatTagMapTable::add(const JvmtiHeapwalkObject& obj, jlong tag) {
  assert(obj.is_value() && obj.is_flat(), "Must be flattened value object");
  JvmtiValueTagMapKey entry(obj);
  bool is_added;
  jlong* value = _table.put_if_absent(entry, tag, &is_added);
  *value = tag; // assign the new tag
}

jlong JvmtiFlatTagMapTable::remove(const JvmtiHeapwalkObject& obj) {
  JvmtiValueTagMapKey entry(obj);
  jlong ret = 0;
  auto clean = [&](JvmtiValueTagMapKey& entry, jlong tag) {
    ret = tag;
    entry.release_handle();
  };
  _table.remove(entry, clean);
  return ret;
}

void JvmtiFlatTagMapTable::entry_iterate(JvmtiValueTagMapKeyClosure* closure) {
  _table.iterate(closure);
}

void JvmtiFlatTagMapTable::clear() {
  struct RemoveAll {
    bool do_entry(JvmtiValueTagMapKey& entry, const jlong& tag) {
      entry.release_handle();
      return true;
    }
  } remove_all;
  // The unlink method of ResourceHashTable gets a pointer to a type whose 'do_entry(K,V)' method is callled
  // while iterating over all the elements of the table. If the do_entry() method returns true the element
  // will be removed.
  // In this case, we always return true from do_entry to clear all the elements.
  _table.unlink(&remove_all);

  assert(_table.number_of_entries() == 0, "should have removed all entries");
}

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

///
/// This file contains the core objects that everything is
/// built from.
///
/// The core objects are:
///
///  dbId - included
///  dbObjectTable
///  dbObjectPage
///  dbTablePage
///

#include <cassert>
#include <cstdint>
#include <cstring>
#include <map>
#include <new>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "boost/container/flat_map.hpp"
#include "dbAttrTable.h"
#include "odb/dbId.h"
#include "odb/dbObject.h"

namespace utl {
class Logger;
}

namespace odb {

template <class T, uint32_t page_size = 128>
class dbTable;
class _dbDatabase;
class _dbProperty;
class dbObjectTable;
template <typename T, uint32_t page_size = 128>
class dbHashTable;
template <typename T>
class dbIntHashTable;
template <typename T>
class dbMatrix;
template <class T, const uint32_t P, const uint32_t S>
class dbPagedVector;

// Widths of the offset and type fields of an object's header.
constexpr uint32_t kOffsetBits = 23;
constexpr uint32_t kTypeBits = 8;
// dbNameObj is the last dbObjectType.
static_assert(static_cast<uint32_t>(dbNameObj) < (1U << kTypeBits),
              "dbObjectType must fit in the type field of the header");

using GetObjTbl_t = dbObjectTable* (dbObject::*)(dbObjectType);

struct MemInfo
{
  void add(const char* str)
  {
    if (str) {
      cnt++;
      size += strlen(str);
    }
  }

  void add(const std::string& str) { add(str.c_str()); }

  template <typename T>
  void add(const std::vector<T>& vec)
  {
    cnt += 1;
    size += vec.size() * sizeof(T);
  }

  template <class T, const uint32_t P, const uint32_t S>
  void add(const dbPagedVector<T, P, S>& vec)
  {
    cnt += 1;
    size += vec.size() * sizeof(T);
  }

  template <class T, uint32_t page_size>
  void add(const dbHashTable<T, page_size>& table)
  {
    cnt += 1;
    size += table.hash_tbl_.size() * sizeof(dbId<T>);
  }

  template <class T>
  void add(const dbIntHashTable<T>& table)
  {
    cnt += 1;
    size += table.hash_tbl_.size() * sizeof(dbId<T>);
  }

  template <typename T>
  void add(const dbMatrix<T>& matrix)
  {
    cnt += 1;
    size += matrix.numElems() * sizeof(T);
  }

  template <typename Key, typename T>
  void add(const std::map<Key, T>& map)
  {
    cnt += 1;
    size += map.size() * (sizeof(Key) + sizeof(T));
  }

  template <typename T>
  void add(const std::map<std::string, T>& map)
  {
    cnt += 1;
    size += map.size() * (sizeof(std::string) + sizeof(T));
    MemInfo& key_info = children["key"];
    for (const auto& [key, value] : map) {
      key_info.cnt += 1;
      key_info.size += key.size();
    }
  }

  template <typename Key, typename T>
  void add(const std::unordered_map<Key, T>& map)
  {
    cnt += 1;
    size += map.size() * (sizeof(Key) + sizeof(T));
  }

  template <typename Key, typename T>
  void add(const boost::container::flat_map<Key, T>& map)
  {
    cnt += 1;
    size += map.size() * (sizeof(Key) + sizeof(T));
  }

  template <typename T>
  void add(const std::unordered_map<std::string, T>& map)
  {
    cnt += 1;
    size += map.size() * (sizeof(std::string) + sizeof(T));
    MemInfo& key_info = children["key"];
    for (const auto& [key, value] : map) {
      key_info.cnt += 1;
      key_info.size += key.size();
    }
  }

  template <typename T>
  void add(const std::set<T>& set)
  {
    cnt += 1;
    size += set.size() * sizeof(T);
  }

  std::map<const char*, MemInfo> children;
  int cnt{0};
  uint64_t size{0};
};

///////////////////////////////////////////////////////////////
/// _dbObject definition
///////////////////////////////////////////////////////////////
class _dbObject : public dbObject
{
 public:
  _dbDatabase* getDatabase() const;
  dbObjectTable* getTable() const;
  dbObjectPage* getObjectPage() const;
  dbObject* getOwner() const;
  dbObjectType getType() const;
  ID getOID() const;
  utl::Logger* getLogger() const;
  bool isAllocated() const { return header_.allocated; }

  // Destroys obj and constructs a new T(args...) in its place, keeping the
  // allocation state and object id that its table assigned.
  template <class T, class... Args>
  static void reconstruct(T* obj, Args&&... args);

 private:
  // Set by the owning dbTable.  It is not persistent.
  struct Header
  {
    // The object's distance from the start of its page.
    uint32_t offset_in_bytes : kOffsetBits = 0;
    // The dbObjectType of the object's table.
    uint32_t type : kTypeBits = 0;
    uint32_t allocated : 1 = 0;
  };

  void initHeader(uint32_t offset_in_bytes, dbObjectType type, bool allocated);

  Header header_;
  ID oid_ = 0;  // cached object id (non-persistent)

  template <class T, uint32_t page_size>
  friend class dbTable;
};

template <class T, class... Args>
void _dbObject::reconstruct(T* obj, Args&&... args)
{
  const _dbObject* old = obj;
  const Header header = old->header_;
  const ID oid = old->oid_;
  obj->~T();
  _dbObject* rebuilt = new (obj) T(std::forward<Args>(args)...);
  rebuilt->header_ = header;
  rebuilt->oid_ = oid;
}

// Maps each public odb type (dbNet) to its implementation type (_dbNet).
// Specialized after each implementation class.
template <typename T>
struct dbImplType;

// Maps each implementation type (_dbNet) back to its public type (dbNet).
// Specialized after each implementation class.
template <typename T>
struct dbPublicType;

template <>
struct dbImplType<dbObject>
{
  using type = _dbObject;
};

template <>
struct dbPublicType<_dbObject>
{
  using type = dbObject;
};

// Returns the implementation object behind a public odb object, with the
// same constness: impl(this) in a const dbNet method is a const _dbNet*.
template <typename T>
auto* impl(T* obj)
{
  using Impl = typename dbImplType<std::remove_const_t<T>>::type;
  using Result = std::conditional_t<std::is_const_v<T>, const Impl, Impl>;
  return reinterpret_cast<Result*>(obj);
}

// Returns the public object for an implementation object, with the same
// constness: pub(net) for a _dbNet* net is a dbNet*.
template <typename T>
auto* pub(T* obj)
{
  using Public = typename dbPublicType<std::remove_const_t<T>>::type;
  using Result = std::conditional_t<std::is_const_v<T>, const Public, Public>;
  return reinterpret_cast<Result*>(obj);
}

///////////////////////////////////////////////////////////////
/// dbObjectTable definition
///////////////////////////////////////////////////////////////
class dbObjectTable
{
 public:
  dbObjectTable(_dbDatabase* db,
                dbObject* owner,
                dbObjectTable* (dbObject::*m)(dbObjectType),
                dbObjectType type,
                uint32_t size);
  virtual ~dbObjectTable() = default;

  dbId<_dbProperty> getPropList(uint32_t oid)
  {
    return prop_list_.getAttr(oid);
  }

  void setPropList(uint32_t oid, const dbId<_dbProperty>& propList)
  {
    prop_list_.setAttr(oid, propList);
  }

  virtual dbObject* getObject(uint32_t id) = 0;
  virtual bool validObject(uint32_t id) = 0;

  dbObjectTable* getObjectTable(dbObjectType type)
  {
    return (owner_->*getObjectTable_)(type);
  }

  // NON-PERSISTANT DATA
  _dbDatabase* db_;
  dbObject* owner_;
  dbObjectType type_;
  uint32_t obj_size_;
  dbObjectTable* (dbObject::*getObjectTable_)(dbObjectType type);

  // PERSISTANT DATA
  dbAttrTable<dbId<_dbProperty>> prop_list_;
};

///////////////////////////////////////////////////////////////
/// _dbFreeObject definition - free-list object
///////////////////////////////////////////////////////////////

class _dbFreeObject : public _dbObject
{
 public:
  uint32_t next_;
  uint32_t prev_;
};

///////////////////////////////////////////////////////////////
/// dbObjectPage definition
///////////////////////////////////////////////////////////////
class dbObjectPage
{
 public:
  bool valid_page() const { return alloc_cnt_ != 0; }

  // NON-PERSISTANT DATA
  dbObjectTable* table_;
  uint32_t page_addr_;
  uint32_t alloc_cnt_;
};

///////////////////////////////////////////////////////////////
/// dbObjectTable implementation
///////////////////////////////////////////////////////////////
inline dbObjectTable::dbObjectTable(_dbDatabase* db,
                                    dbObject* owner,
                                    dbObjectTable* (dbObject::*m)(dbObjectType),
                                    dbObjectType type,
                                    uint32_t size)
    : db_(db), owner_(owner), type_(type), obj_size_(size), getObjectTable_(m)
{
  // Objects must be greater than 16-bytes
  assert(size >= sizeof(_dbFreeObject));
}

///////////////////////////////////////////////////////////////
/// _dbObject inlines
///////////////////////////////////////////////////////////////

inline _dbObject* dbObject::getImpl()
{
  return impl(this);
}

inline const _dbObject* dbObject::getImpl() const
{
  return impl(this);
}

inline dbObject::ID _dbObject::getOID() const
{
  return oid_;
}

inline dbObjectTable* _dbObject::getTable() const
{
  dbObjectPage* page = getObjectPage();
  return page->table_;
}

inline _dbDatabase* _dbObject::getDatabase() const
{
  dbObjectPage* page = getObjectPage();
  return page->table_->db_;
}

inline dbObject* _dbObject::getOwner() const
{
  dbObjectPage* page = getObjectPage();
  return page->table_->owner_;
}

inline void _dbObject::initHeader(const uint32_t offset_in_bytes,
                                  const dbObjectType type,
                                  const bool allocated)
{
  header_.offset_in_bytes = offset_in_bytes;
  header_.type = type;
  header_.allocated = allocated;
}

inline dbObjectType _dbObject::getType() const
{
  return static_cast<dbObjectType>(header_.type);
}

inline dbObjectPage* _dbObject::getObjectPage() const
{
  const uint32_t offset = header_.offset_in_bytes;
  char* base = (char*) this - offset;
  dbObjectPage* page = (dbObjectPage*) (base - sizeof(dbObjectPage));
  return page;
}

}  // namespace odb

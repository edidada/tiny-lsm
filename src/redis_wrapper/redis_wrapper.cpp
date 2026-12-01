#include "../../include/redis_wrapper/redis_wrapper.h"
#include "../../include/config/config.h"
#include "../../include/consts.h"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <optional>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace tiny_lsm {

// ************************ Redis Helper Func *************************
RedisWrapper::RedisWrapper(const std::string &db_path) {
  this->lsm = std::make_unique<LSM>(db_path);
}

std::vector<std::string>
get_fileds_from_hash_value(const std::optional<std::string> &field_list_opt) {
  std::string field_list = field_list_opt.value_or("");
  if (!field_list.empty()) {
    // 值的前缀需要去掉, 剩下的是用分隔符连接的字段列表
    const std::string &preffix =
        TomlConfig::getInstance().getRedisHashValuePreffix();
    if (field_list.rfind(preffix, 0) == 0) {
      field_list = field_list.substr(preffix.size());
    }
  }
  std::vector<std::string> fields;
  std::istringstream iss(field_list);
  std::string token;
  while (std::getline(
      iss, token, TomlConfig::getInstance().getRedisFieldSeparator())) {
    fields.push_back(token);
  }
  return fields;
}

std::string get_hash_value_from_fields(const std::vector<std::string> &fields) {
  std::ostringstream oss;
  oss << TomlConfig::getInstance().getRedisHashValuePreffix();
  for (size_t i = 0; i < fields.size(); ++i) {
    if (i > 0) {
      oss << TomlConfig::getInstance().getRedisFieldSeparator();
    }
    oss << fields[i];
  }
  return oss.str();
}

inline std::string get_hash_filed_key(const std::string &key,
                                      const std::string &field) {
  return TomlConfig::getInstance().getRedisFieldPrefix() + key + "_" + field;
}

inline bool is_value_hash(const std::string &key) {
  return key.find(TomlConfig::getInstance().getRedisHashValuePreffix()) == 0;
}

inline std::string get_explire_key(const std::string &key) {
  return TomlConfig::getInstance().getRedisExpireHeader() + key;
}

std::string get_zset_key_socre(const std::string &key,
                               const std::string &score) {
  std::ostringstream oss;
  oss << std::setw(TomlConfig::getInstance().getRedisSortedSetScoreLen())
      << std::setfill('0') << score;
  return TomlConfig::getInstance().getRedisSortedSetPrefix() + key + "_SCORE_" +
         oss.str();
}

inline std::string get_zset_key_elem(const std::string &key,
                                     const std::string &elem) {
  return TomlConfig::getInstance().getRedisSortedSetPrefix() + key + "_ELEM_" +
         elem;
}

inline std::string get_zset_key_preffix(const std::string &key) {
  return TomlConfig::getInstance().getRedisSortedSetPrefix() + key + "_";
}

inline std::string get_zset_score_preffix(const std::string &key) {
  return TomlConfig::getInstance().getRedisSortedSetPrefix() + key + "_SCORE_";
}

inline std::string get_zset_elem_preffix(const std::string &key) {
  return TomlConfig::getInstance().getRedisSortedSetPrefix() + key + "_ELEM_";
}

inline std::string get_zset_score_item(const std::string &key) {
  const std::string score_prefix = "_SCORE_";
  size_t score_pos = key.find(score_prefix);
  if (score_pos == std::string::npos) {
    return "";
  }
  return key.substr(score_pos + score_prefix.size());
}

inline std::string get_set_key_preffix(const std::string &key) {
  return TomlConfig::getInstance().getRedisSetPrefix() + key + "_";
}

inline std::string get_set_member_key(const std::string &key,
                                      const std::string &elem) {
  return TomlConfig::getInstance().getRedisSetPrefix() + key + "_" + elem;
}

inline std::string get_set_member_value() { return "1"; }

inline std::string get_set_member_prefix(const std::string &key) {
  return TomlConfig::getInstance().getRedisSetPrefix() + key + "_";
}

bool is_expired(const std::optional<std::string> &expire_str,
                std::time_t *now_time) {
  if (!expire_str.has_value()) {
    return false;
  }
  std::time_t now_time_t = std::time(nullptr);
  if (now_time != nullptr) {
    *now_time = now_time_t;
  }
  // 过期时间点严格早于当前时间才算过期
  return std::stoll(expire_str.value()) <= now_time_t;
}

std::string get_expire_time(const std::string &seconds_count) {
  auto now_time_t = std::time(nullptr);
  auto time_add = std::stoll(seconds_count);
  return std::to_string(now_time_t + time_add);
}

std::vector<std::string> split(const std::string &str, char delimiter) {
  std::vector<std::string> tokens;
  std::istringstream iss(str);
  std::string token;
  while (std::getline(iss, token, delimiter)) {
    tokens.push_back(token);
  }
  return tokens;
}

std::string join(const std::vector<std::string> &elements, char delimiter) {
  std::ostringstream oss;
  for (size_t i = 0; i < elements.size(); ++i) {
    if (i > 0) {
      oss << delimiter;
    }
    oss << elements[i];
  }
  return oss.str();
}

// ************************ 过期清理 *************************
bool RedisWrapper::expire_hash_clean(
    const std::string &key, std::shared_lock<std::shared_mutex> &rlock) {
  std::string expire_key = get_explire_key(key);
  if (!is_expired(lsm->get(expire_key), nullptr)) {
    return false;
  }

  // 锁升级后清理整个哈希
  rlock.unlock();
  std::unique_lock<std::shared_mutex> wlock(redis_mtx);

  auto fields = get_fileds_from_hash_value(lsm->get(key));
  for (const auto &field : fields) {
    lsm->remove(get_hash_filed_key(key, field));
  }
  // 只删除字段值, 保留字段列表: 过期后重新写入同一字段时按"字段已存在"
  // 计算新增数, 与字段列表保持一致 (读取类命令此时都会因 key 过期返回空)
  lsm->remove(expire_key);
  return true;
}

bool RedisWrapper::expire_list_clean(
    const std::string &key, std::shared_lock<std::shared_mutex> &rlock) {
  std::string expire_key = get_explire_key(key);
  if (!is_expired(lsm->get(expire_key), nullptr)) {
    return false;
  }

  rlock.unlock();
  std::unique_lock<std::shared_mutex> wlock(redis_mtx);
  lsm->remove(key);
  lsm->remove(expire_key);
  return true;
}

bool RedisWrapper::expire_zset_clean(
    const std::string &key, std::shared_lock<std::shared_mutex> &rlock) {
  std::string expire_key = get_explire_key(key);
  if (!is_expired(lsm->get(expire_key), nullptr)) {
    return false;
  }

  rlock.unlock();
  std::unique_lock<std::shared_mutex> wlock(redis_mtx);

  lsm->remove(key);
  lsm->remove(expire_key);

  std::string preffix = get_zset_key_preffix(key);
  auto result = lsm->lsm_iters_monotony_predicate(
      0, [&preffix](const std::string &elem) {
        return -elem.compare(0, preffix.size(), preffix);
      });
  if (result.has_value()) {
    auto [begin, end] = result.value();
    std::vector<std::string> remove_vec;
    for (; begin != end; ++begin) {
      remove_vec.push_back(begin->first);
    }
    if (!remove_vec.empty()) {
      lsm->remove_batch(remove_vec);
    }
  }
  return true;
}

bool RedisWrapper::expire_set_clean(const std::string &key,
                                    std::shared_lock<std::shared_mutex> &rlock) {
  std::string expire_key = get_explire_key(key);
  if (!is_expired(lsm->get(expire_key), nullptr)) {
    return false;
  }

  rlock.unlock();
  std::unique_lock<std::shared_mutex> wlock(redis_mtx);

  lsm->remove(key);
  lsm->remove(expire_key);

  std::string preffix = get_set_key_preffix(key);
  auto result = lsm->lsm_iters_monotony_predicate(
      0, [&preffix](const std::string &elem) {
        return -elem.compare(0, preffix.size(), preffix);
      });
  if (result.has_value()) {
    auto [begin, end] = result.value();
    std::vector<std::string> remove_vec;
    for (; begin != end; ++begin) {
      remove_vec.push_back(begin->first);
    }
    if (!remove_vec.empty()) {
      lsm->remove_batch(remove_vec);
    }
  }
  return true;
}

// ************************* Redis Command *************************
// 基础操作
std::string RedisWrapper::set(std::vector<std::string> &args) {
  return redis_set(args[1], args[2]);
}
std::string RedisWrapper::get(std::vector<std::string> &args) {
  return redis_get(args[1]);
}
std::string RedisWrapper::del(std::vector<std::string> &args) {
  return redis_del(args);
}
std::string RedisWrapper::incr(std::vector<std::string> &args) {
  return redis_incr(args[1]);
}

std::string RedisWrapper::decr(std::vector<std::string> &args) {
  return redis_decr(args[1]);
}

std::string RedisWrapper::expire(std::vector<std::string> &args) {
  return redis_expire(args[1], args[2]);
}

std::string RedisWrapper::ttl(std::vector<std::string> &args) {
  return redis_ttl(args[1]);
}

// 哈希操作
std::string RedisWrapper::hset(std::vector<std::string> &args) {
  if (args.size() < 4 || (args.size() - 1) % 2 != 1) {
    return "-ERR wrong number of arguments for 'hset' command\r\n";
  }

  const std::string &key = args[1];
  std::vector<std::pair<std::string, std::string>> fieldValues;

  for (size_t i = 2; i < args.size(); i += 2) {
    if (i + 1 >= args.size()) {
      break;
    }
    fieldValues.emplace_back(args[i], args[i + 1]);
  }
  return redis_hset_batch(key, fieldValues);
}

std::string RedisWrapper::hget(std::vector<std::string> &args) {
  return redis_hget(args[1], args[2]);
}

std::string RedisWrapper::hdel(std::vector<std::string> &args) {
  return redis_hdel(args[1], args[2]);
}

std::string RedisWrapper::hkeys(std::vector<std::string> &args) {
  return redis_hkeys(args[1]);
}

// 链表操作
std::string RedisWrapper::lpush(std::vector<std::string> &args) {
  return redis_lpush(args[1], args[2]);
}
std::string RedisWrapper::rpush(std::vector<std::string> &args) {
  return redis_rpush(args[1], args[2]);
}
std::string RedisWrapper::lpop(std::vector<std::string> &args) {
  return redis_lpop(args[1]);
}
std::string RedisWrapper::rpop(std::vector<std::string> &args) {
  return redis_rpop(args[1]);
}
std::string RedisWrapper::llen(std::vector<std::string> &args) {
  return redis_llen(args[1]);
}
std::string RedisWrapper::lrange(std::vector<std::string> &args) {
  int start = std::stoi(args[2]);
  int end = std::stoi(args[3]);
  return redis_lrange(args[1], start, end);
}

// 有序集合操作
std::string RedisWrapper::zadd(std::vector<std::string> &args) {
  return redis_zadd(args);
}

std::string RedisWrapper::zrem(std::vector<std::string> &args) {
  return redis_zrem(args);
}

std::string RedisWrapper::zrange(std::vector<std::string> &args) {
  return redis_zrange(args);
}

std::string RedisWrapper::zcard(std::vector<std::string> &args) {
  return redis_zcard(args[1]);
}

std::string RedisWrapper::zscore(std::vector<std::string> &args) {
  return redis_zscore(args[1], args[2]);
}
std::string RedisWrapper::zincrby(std::vector<std::string> &args) {
  return redis_zincrby(args[1], args[2], args[3]);
}

std::string RedisWrapper::zrank(std::vector<std::string> &args) {
  return redis_zrank(args[1], args[2]);
}

// 无序集合操作
std::string RedisWrapper::sadd(std::vector<std::string> &args) {
  return redis_sadd(args);
}

std::string RedisWrapper::srem(std::vector<std::string> &args) {
  return redis_srem(args);
}

std::string RedisWrapper::sismember(std::vector<std::string> &args) {
  return redis_sismember(args[1], args[2]);
}

std::string RedisWrapper::scard(std::vector<std::string> &args) {
  return redis_scard(args[1]);
}

std::string RedisWrapper::smembers(std::vector<std::string> &args) {
  return redis_smembers(args[1]);
}

void RedisWrapper::clear() { this->lsm->clear(); }
void RedisWrapper::flushall() { this->lsm->flush(); }

// *********************** Redis ***********************
// 基础操作
std::string RedisWrapper::redis_incr(const std::string &key) {
  std::unique_lock<std::shared_mutex> lock(redis_mtx); // 自增需要原子性
  auto original_value = this->lsm->get(key);
  if (!original_value.has_value()) {
    this->lsm->put(key, "1");
    return "1";
  }
  auto new_value = std::to_string(std::stoll(original_value.value()) + 1);
  this->lsm->put(key, new_value);
  return new_value;
}

std::string RedisWrapper::redis_decr(const std::string &key) {
  std::unique_lock<std::shared_mutex> lock(redis_mtx);
  auto original_value = this->lsm->get(key);
  if (!original_value.has_value()) {
    this->lsm->put(key, "-1");
    return "-1";
  }
  auto new_value = std::to_string(std::stoll(original_value.value()) - 1);
  this->lsm->put(key, new_value);
  return new_value;
}

std::string RedisWrapper::redis_del(std::vector<std::string> &args) {
  std::unique_lock<std::shared_mutex> lock(redis_mtx);
  int del_count = 0;
  for (size_t idx = 1; idx < args.size(); ++idx) {
    const std::string &key = args[idx];
    auto value = lsm->get(key);

    if (value.has_value()) {
      // 哈希类型的 value 还需要连带删除其所有字段
      if (is_value_hash(value.value())) {
        auto fields = get_fileds_from_hash_value(value);
        for (const auto &field : fields) {
          lsm->remove(get_hash_filed_key(key, field));
        }
      }
      lsm->remove(key);
      del_count++;
    }

    std::string expire_key = get_explire_key(key);
    if (lsm->get(expire_key).has_value()) {
      lsm->remove(expire_key);
    }
  }
  return ":" + std::to_string(del_count) + "\r\n";
}

std::string RedisWrapper::redis_expire(const std::string &key,
                                       std::string seconds_count) {
  std::unique_lock<std::shared_mutex> lock(redis_mtx);
  lsm->put(get_explire_key(key), get_expire_time(seconds_count));
  return ":1\r\n";
}

std::string RedisWrapper::redis_set(std::string &key, std::string &value) {
  std::unique_lock<std::shared_mutex> lock(redis_mtx);
  lsm->put(key, value);
  // SET 会清除原来的过期时间
  std::string expire_key = get_explire_key(key);
  if (lsm->get(expire_key).has_value()) {
    lsm->remove(expire_key);
  }
  return "+OK\r\n";
}

std::string RedisWrapper::redis_get(std::string &key) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);

  auto key_query = lsm->get(key);
  std::string expire_key = get_explire_key(key);
  auto expire_query = lsm->get(expire_key);

  if (key_query.has_value()) {
    if (expire_query.has_value() && is_expired(expire_query, nullptr)) {
      // 已过期, 升级为写锁后清理
      rlock.unlock();
      std::unique_lock<std::shared_mutex> wlock(redis_mtx);
      lsm->remove(key);
      lsm->remove(expire_key);
      return "$-1\r\n";
    }
    return "$" + std::to_string(key_query.value().size()) + "\r\n" +
           key_query.value() + "\r\n";
  }

  if (expire_query.has_value()) {
    rlock.unlock();
    std::unique_lock<std::shared_mutex> wlock(redis_mtx);
    lsm->remove(expire_key);
  }
  return "$-1\r\n";
}

std::string RedisWrapper::redis_ttl(std::string &key) {
  std::shared_lock<std::shared_mutex> lock(redis_mtx);

  auto key_query = lsm->get(key);
  std::string expire_key = get_explire_key(key);
  auto expire_query = lsm->get(expire_key);

  // key 不存在返回 -2
  if (!key_query.has_value()) {
    return ":-2\r\n";
  }
  // 没有设置过期时间返回 -1
  if (!expire_query.has_value()) {
    return ":-1\r\n";
  }

  std::time_t now_time_t = 0;
  if (is_expired(expire_query, &now_time_t)) {
    return ":-2\r\n";
  }
  return ":" + std::to_string(std::stoll(expire_query.value()) - now_time_t) +
         "\r\n";
}

// 哈希操作
std::string RedisWrapper::redis_hset_batch(
    const std::string &key,
    std::vector<std::pair<std::string, std::string>> &field_value_pairs) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_hash_clean(key, rlock);
  if (!expired) {
    rlock.unlock();
  }
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  auto field_list_opt = lsm->get(key);
  auto field_list = get_fileds_from_hash_value(field_list_opt);

  int added_count = 0;
  std::unordered_set<std::string> existing_fields(field_list.begin(),
                                                  field_list.end());

  for (const auto &[field, value] : field_value_pairs) {
    lsm->put(get_hash_filed_key(key, field), value);
    if (existing_fields.count(field) == 0) {
      field_list.push_back(field);
      existing_fields.insert(field);
      added_count++;
    }
  }

  lsm->put(key, get_hash_value_from_fields(field_list));
  return ":" + std::to_string(added_count) + "\r\n";
}

std::string RedisWrapper::redis_hset(const std::string &key,
                                     const std::string &field,
                                     const std::string &value) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_hash_clean(key, rlock);
  if (!expired) {
    rlock.unlock();
  }
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  lsm->put(get_hash_filed_key(key, field), value);

  auto field_list_opt = lsm->get(key);
  auto field_list = get_fileds_from_hash_value(field_list_opt);

  if (std::find(field_list.begin(), field_list.end(), field) ==
      field_list.end()) {
    field_list.push_back(field);
    lsm->put(key, get_hash_value_from_fields(field_list));
  }
  return "+OK\r\n";
}

std::string RedisWrapper::redis_hget(const std::string &key,
                                     const std::string &field) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_hash_clean(key, rlock);
  if (expired) {
    return "$-1\r\n";
  }

  auto value_opt = lsm->get(get_hash_filed_key(key, field));
  if (!value_opt.has_value()) {
    return "$-1\r\n";
  }
  return "$" + std::to_string(value_opt->size()) + "\r\n" + value_opt.value() +
         "\r\n";
}

std::string RedisWrapper::redis_hdel(const std::string &key,
                                     const std::string &field) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_hash_clean(key, rlock);
  if (expired) {
    return ":0\r\n";
  }
  rlock.unlock();
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  int del_count = 0;
  if (lsm->get(get_hash_filed_key(key, field)).has_value()) {
    del_count++;
    lsm->remove(get_hash_filed_key(key, field));
  }

  auto field_list = get_fileds_from_hash_value(lsm->get(key));
  auto find_res = std::find(field_list.begin(), field_list.end(), field);
  if (find_res != field_list.end()) {
    field_list.erase(find_res);
    if (field_list.empty()) {
      lsm->remove(key);
    } else {
      lsm->put(key, get_hash_value_from_fields(field_list));
    }
  }
  return ":" + std::to_string(del_count) + "\r\n";
}

std::string RedisWrapper::redis_hkeys(const std::string &key) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_hash_clean(key, rlock);
  if (expired) {
    return "*0\r\n";
  }

  auto fields = get_fileds_from_hash_value(lsm->get(key));
  std::string res = "*" + std::to_string(fields.size()) + "\r\n";
  for (const auto &field : fields) {
    res += "$" + std::to_string(field.size()) + "\r\n" + field + "\r\n";
  }
  return res;
}

// 链表操作
std::string RedisWrapper::redis_lpush(const std::string &key,
                                      const std::string &value) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_list_clean(key, rlock);
  if (!expired) {
    rlock.unlock();
  }
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  std::string list_value = lsm->get(key).value_or("");
  if (!list_value.empty()) {
    list_value =
        value + TomlConfig::getInstance().getRedisListSeparator() + list_value;
  } else {
    list_value = value;
  }
  lsm->put(key, list_value);

  auto elements =
      split(list_value, TomlConfig::getInstance().getRedisListSeparator());
  return ":" + std::to_string(elements.size()) + "\r\n";
}

std::string RedisWrapper::redis_rpush(const std::string &key,
                                      const std::string &value) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_list_clean(key, rlock);
  if (!expired) {
    rlock.unlock();
  }
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  std::string list_value = lsm->get(key).value_or("");
  if (!list_value.empty()) {
    list_value =
        list_value + TomlConfig::getInstance().getRedisListSeparator() + value;
  } else {
    list_value = value;
  }
  lsm->put(key, list_value);

  auto elements =
      split(list_value, TomlConfig::getInstance().getRedisListSeparator());
  return ":" + std::to_string(elements.size()) + "\r\n";
}

std::string RedisWrapper::redis_lpop(const std::string &key) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_list_clean(key, rlock);
  if (expired) {
    return "$-1\r\n";
  }
  rlock.unlock();
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  auto list_opt = lsm->get(key);
  if (!list_opt.has_value()) {
    return "$-1\r\n";
  }

  auto elements =
      split(list_opt.value(), TomlConfig::getInstance().getRedisListSeparator());
  if (elements.empty()) {
    return "$-1\r\n";
  }

  std::string value = elements.front();
  elements.erase(elements.begin());
  if (elements.empty()) {
    lsm->remove(key);
  } else {
    lsm->put(key,
             join(elements, TomlConfig::getInstance().getRedisListSeparator()));
  }
  return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
}

std::string RedisWrapper::redis_rpop(const std::string &key) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_list_clean(key, rlock);
  if (expired) {
    return "$-1\r\n";
  }
  rlock.unlock();
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  auto list_opt = lsm->get(key);
  if (!list_opt.has_value()) {
    return "$-1\r\n";
  }

  auto elements =
      split(list_opt.value(), TomlConfig::getInstance().getRedisListSeparator());
  if (elements.empty()) {
    return "$-1\r\n";
  }

  std::string value = elements.back();
  elements.pop_back();
  if (elements.empty()) {
    lsm->remove(key);
  } else {
    lsm->put(key,
             join(elements, TomlConfig::getInstance().getRedisListSeparator()));
  }
  return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
}

std::string RedisWrapper::redis_llen(const std::string &key) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_list_clean(key, rlock);
  if (expired) {
    return ":0\r\n";
  }

  auto list_opt = lsm->get(key);
  if (!list_opt.has_value()) {
    return ":0\r\n";
  }
  auto elements =
      split(list_opt.value(), TomlConfig::getInstance().getRedisListSeparator());
  return ":" + std::to_string(elements.size()) + "\r\n";
}

std::string RedisWrapper::redis_lrange(const std::string &key, int start,
                                       int stop) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_list_clean(key, rlock);
  if (expired) {
    return "*0\r\n";
  }

  auto list_opt = lsm->get(key);
  if (!list_opt.has_value()) {
    return "*0\r\n";
  }
  auto elements =
      split(list_opt.value(), TomlConfig::getInstance().getRedisListSeparator());
  if (elements.empty()) {
    return "*0\r\n";
  }

  int size = static_cast<int>(elements.size());
  if (start < 0) {
    start += size;
  }
  if (stop < 0) {
    stop += size;
  }
  if (start < 0) {
    start = 0;
  }
  if (stop >= size) {
    stop = size - 1;
  }
  if (start > stop) {
    return "*0\r\n";
  }

  std::ostringstream oss;
  oss << "*" << (stop - start + 1) << "\r\n";
  for (int i = start; i <= stop; ++i) {
    oss << "$" << elements[i].size() << "\r\n" << elements[i] << "\r\n";
  }
  return oss.str();
}

// 有序集合操作
std::string RedisWrapper::redis_zadd(std::vector<std::string> &args) {
  std::string key = args[1];
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_zset_clean(key, rlock);
  if (!expired) {
    rlock.unlock();
  }
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  std::vector<std::pair<std::string, std::string>> put_kvs;
  std::vector<std::string> remove_keys;

  // 直接以 _ 前缀作为有序集合存在的标记
  auto marker = get_zset_key_preffix(key);
  if (!lsm->get(marker).has_value()) {
    put_kvs.emplace_back(key, marker);
  }

  int added_count = 0;
  for (size_t i = 2; i + 1 < args.size(); i += 2) {
    std::string score = args[i];
    std::string elem = args[i + 1];
    std::string key_score = get_zset_key_socre(key, score);
    std::string key_elem = get_zset_key_elem(key, elem);

    auto query_elem = lsm->get(key_elem);
    if (query_elem.has_value()) {
      std::string original_score = query_elem.value();
      if (original_score == score) {
        continue; // 分数没变, 无需更新
      }
      remove_keys.push_back(get_zset_key_socre(key, original_score));
    }
    put_kvs.emplace_back(key_score, elem);
    put_kvs.emplace_back(key_elem, score);
    added_count++;
  }

  if (!remove_keys.empty()) {
    lsm->remove_batch(remove_keys);
  }
  lsm->put_batch(put_kvs);

  return ":" + std::to_string(added_count) + "\r\n";
}

std::string RedisWrapper::redis_zrem(std::vector<std::string> &args) {
  if (args.size() < 3) {
    return "-ERR wrong number of arguments for 'zrem' command\r\n";
  }

  std::string key = args[1];
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_zset_clean(key, rlock);
  if (expired) {
    return ":0\r\n";
  }
  rlock.unlock();
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  int removed_count = 0;
  for (size_t i = 2; i < args.size(); ++i) {
    std::string key_elem = get_zset_key_elem(key, args[i]);
    auto query_elem = lsm->get(key_elem);
    if (!query_elem.has_value()) {
      continue;
    }
    lsm->remove(get_zset_key_socre(key, query_elem.value()));
    lsm->remove(key_elem);
    removed_count++;
  }
  return ":" + std::to_string(removed_count) + "\r\n";
}

std::string RedisWrapper::redis_zrange(std::vector<std::string> &args) {
  std::string key = args[1];
  int start = std::stoi(args[2]);
  int stop = std::stoi(args[3]);

  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_zset_clean(key, rlock);
  if (expired) {
    return "*0\r\n";
  }

  // 按 score 顺序遍历即可得到 ZRANGE 要求的顺序
  std::string preffix_score = get_zset_score_preffix(key);
  auto result = lsm->lsm_iters_monotony_predicate(
      0, [&preffix_score](const std::string &elem) {
        return -elem.compare(0, preffix_score.size(), preffix_score);
      });
  if (!result.has_value()) {
    return "*0\r\n";
  }

  std::vector<std::pair<std::string, std::string>> elements; // {score, elem}
  auto [begin, end] = result.value();
  for (; begin != end; ++begin) {
    elements.emplace_back(get_zset_score_item(begin->first), begin->second);
  }

  int size = static_cast<int>(elements.size());
  if (start < 0) {
    start += size;
  }
  if (stop < 0) {
    stop += size;
  }
  if (start < 0) {
    start = 0;
  }
  if (stop >= size) {
    stop = size - 1;
  }
  if (start > stop) {
    return "*0\r\n";
  }

  std::ostringstream oss;
  oss << "*" << (stop - start + 1) << "\r\n";
  for (int i = start; i <= stop; ++i) {
    oss << "$" << elements[i].second.size() << "\r\n" << elements[i].second
        << "\r\n";
  }
  return oss.str();
}

std::string RedisWrapper::redis_zcard(const std::string &key) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_zset_clean(key, rlock);
  if (expired) {
    return ":0\r\n";
  }

  std::string preffix = get_zset_score_preffix(key);
  auto result = lsm->lsm_iters_monotony_predicate(
      0, [&preffix](const std::string &elem) {
        return -elem.compare(0, preffix.size(), preffix);
      });
  if (!result.has_value()) {
    return ":0\r\n";
  }

  int count = 0;
  auto [begin, end] = result.value();
  for (; begin != end; ++begin) {
    count++;
  }
  return ":" + std::to_string(count) + "\r\n";
}

std::string RedisWrapper::redis_zscore(const std::string &key,
                                       const std::string &elem) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_zset_clean(key, rlock);
  if (expired) {
    return "$-1\r\n";
  }

  auto query_elem = lsm->get(get_zset_key_elem(key, elem));
  if (!query_elem.has_value()) {
    return "$-1\r\n";
  }
  return "$" + std::to_string(query_elem.value().size()) + "\r\n" +
         query_elem.value() + "\r\n";
}

std::string RedisWrapper::redis_zincrby(const std::string &key,
                                        const std::string &increment,
                                        const std::string &elem) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_zset_clean(key, rlock);
  if (!expired) {
    rlock.unlock();
  }
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  std::string key_elem = get_zset_key_elem(key, elem);
  auto query_elem = lsm->get(key_elem);

  long long new_score = 0;
  if (query_elem.has_value()) {
    new_score = std::stoll(query_elem.value()) + std::stoll(increment);
    lsm->remove(get_zset_key_socre(key, query_elem.value()));
  } else {
    new_score = std::stoll(increment);
  }

  std::string score_str = std::to_string(new_score);
  lsm->put(key_elem, score_str);
  lsm->put(get_zset_key_socre(key, score_str), elem);

  return ":" + score_str + "\r\n";
}

std::string RedisWrapper::redis_zrank(const std::string &key,
                                      const std::string &elem) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_zset_clean(key, rlock);
  if (expired) {
    return "$-1\r\n";
  }

  auto query_elem = lsm->get(get_zset_key_elem(key, elem));
  if (!query_elem.has_value()) {
    return "$-1\r\n";
  }
  std::string key_score = get_zset_key_socre(key, query_elem.value());

  std::string preffix_score = get_zset_key_preffix(key);
  auto result = lsm->lsm_iters_monotony_predicate(
      0, [&preffix_score](const std::string &item) {
        return -item.compare(0, preffix_score.size(), preffix_score);
      });
  if (!result.has_value()) {
    return "$-1\r\n";
  }

  int rank = 0;
  auto [begin, end] = result.value();
  for (; begin != end; ++begin) {
    if (begin->first == key_score) {
      return ":" + std::to_string(rank) + "\r\n";
    }
    rank++;
  }
  return "$-1\r\n";
}

// 无序集合操作
std::string RedisWrapper::redis_sadd(std::vector<std::string> &args) {
  std::string key = args[1];
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_set_clean(key, rlock);
  if (!expired) {
    rlock.unlock();
  }
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  std::vector<std::pair<std::string, std::string>> put_kvs;
  int added_count = 0;
  for (size_t i = 2; i < args.size(); ++i) {
    std::string member_key = get_set_member_key(key, args[i]);
    if (!lsm->get(member_key).has_value()) {
      put_kvs.emplace_back(member_key, get_set_member_value());
      added_count++;
    }
  }

  // 维护集合大小, 作为 SCARD 的快速路径
  auto key_query = lsm->get(key);
  int set_size = added_count;
  if (key_query.has_value()) {
    set_size += std::stoi(key_query.value());
  }
  put_kvs.emplace_back(key, std::to_string(set_size));

  lsm->put_batch(put_kvs);
  return ":" + std::to_string(added_count) + "\r\n";
}

std::string RedisWrapper::redis_srem(std::vector<std::string> &args) {
  std::string key = args[1];
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_set_clean(key, rlock);
  if (expired) {
    return ":0\r\n";
  }
  rlock.unlock();
  std::unique_lock<std::shared_mutex> lock(redis_mtx);

  std::vector<std::string> del_keys;
  for (size_t i = 2; i < args.size(); ++i) {
    std::string member_key = get_set_member_key(key, args[i]);
    if (lsm->get(member_key).has_value()) {
      del_keys.push_back(member_key);
    }
  }

  auto key_query = lsm->get(key);
  int set_size = static_cast<int>(key_query.has_value()
                                      ? std::stoi(key_query.value()) -
                                            static_cast<int>(del_keys.size())
                                      : -static_cast<int>(del_keys.size()));
  if (set_size < 0) {
    set_size = 0;
  }
  lsm->put(key, std::to_string(set_size));
  if (!del_keys.empty()) {
    lsm->remove_batch(del_keys);
  }
  return ":" + std::to_string(del_keys.size()) + "\r\n";
}

std::string RedisWrapper::redis_sismember(const std::string &key,
                                          const std::string &member) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_set_clean(key, rlock);
  if (expired) {
    return ":0\r\n";
  }

  if (lsm->get(get_set_member_key(key, member)).has_value()) {
    return ":1\r\n";
  }
  return ":0\r\n";
}

std::string RedisWrapper::redis_scard(const std::string &key) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_set_clean(key, rlock);
  if (expired) {
    return ":0\r\n";
  }

  auto key_query = lsm->get(key);
  if (key_query.has_value()) {
    return ":" + key_query.value() + "\r\n";
  }
  return ":0\r\n";
}

std::string RedisWrapper::redis_smembers(const std::string &key) {
  std::shared_lock<std::shared_mutex> rlock(redis_mtx);
  bool expired = expire_set_clean(key, rlock);
  if (expired) {
    return "*0\r\n";
  }

  std::string prefix = get_set_member_prefix(key);
  auto result = lsm->lsm_iters_monotony_predicate(
      0, [&prefix](const std::string &item) {
        return -item.compare(0, prefix.size(), prefix);
      });
  if (!result.has_value()) {
    return "*0\r\n";
  }

  std::vector<std::string> members;
  auto [begin, end] = result.value();
  for (; begin != end; ++begin) {
    members.push_back(begin->first.substr(prefix.size()));
  }

  std::ostringstream oss;
  oss << "*" << members.size() << "\r\n";
  for (const auto &member : members) {
    oss << "$" << member.size() << "\r\n" << member << "\r\n";
  }
  return oss.str();
}
} // namespace tiny_lsm

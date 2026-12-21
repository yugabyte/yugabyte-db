// Copyright (c) YugabyteDB, Inc.

package api.v2.mappers;

import com.fasterxml.jackson.annotation.JsonSetter;
import com.fasterxml.jackson.annotation.Nulls;
import com.fasterxml.jackson.databind.DeserializationFeature;
import com.fasterxml.jackson.databind.ObjectMapper;
import java.util.Set;
import play.libs.Json;

/**
 * A copy of Json.mapper() that reads an unknown enum value as null. A Set drops the null; a List
 * keeps it. A null does not replace a field default, so required fields keep a value. Used to read
 * stored task details, so one bad value cannot fail the task list.
 */
final class LenientEnumMapper {
  private record Copy(ObjectMapper base, ObjectMapper lenient) {}

  private static volatile Copy copy;

  private LenientEnumMapper() {}

  // Rebuilt only when Play replaces Json.mapper(), so the deserializer cache is kept.
  static ObjectMapper get() {
    ObjectMapper base = Json.mapper();
    Copy current = copy;
    if (current == null || current.base() != base) {
      ObjectMapper lenient =
          base.copy().enable(DeserializationFeature.READ_UNKNOWN_ENUM_VALUES_AS_NULL);
      lenient.configOverride(Set.class).setSetterInfo(JsonSetter.Value.forContentNulls(Nulls.SKIP));
      lenient.setDefaultSetterInfo(JsonSetter.Value.forValueNulls(Nulls.SKIP));
      current = new Copy(base, lenient);
      copy = current;
    }
    return current.lenient();
  }
}

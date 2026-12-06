package openapitools;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonMappingException;
import com.fasterxml.jackson.databind.exc.InvalidFormatException;
import com.yugabyte.yw.common.PlatformServiceException;
import java.lang.annotation.ElementType;
import java.lang.annotation.Retention;
import java.lang.annotation.RetentionPolicy;
import java.lang.annotation.Target;
import java.text.SimpleDateFormat;
import java.time.OffsetDateTime;
import java.util.*;
import javax.validation.ConstraintViolation;
import javax.validation.Validation;
import javax.validation.Validator;
import javax.validation.ValidatorFactory;
import play.mvc.With;

public class OpenAPIUtils {

  @With(ApiCall.class)
  @Target({ElementType.TYPE, ElementType.METHOD})
  @Retention(RetentionPolicy.RUNTIME)
  public @interface ApiAction {}

  public static <T> void validate(T obj) {
    ValidatorFactory factory = Validation.buildDefaultValidatorFactory();
    Validator validator = factory.getValidator();
    Set<ConstraintViolation<T>> constraintViolations = validator.validate(obj);
    if (constraintViolations.size() > 0) {
      StringBuilder errors = new StringBuilder();
      for (ConstraintViolation<T> contraintes : constraintViolations) {
        errors.append(
            String.format(
                "%s.%s %s\n",
                contraintes.getRootBeanClass().getSimpleName(),
                contraintes.getPropertyPath(),
                contraintes.getMessage()));
      }
      throw new PlatformServiceException(BAD_REQUEST, "Bean validation : " + errors);
    }
  }

  /** Throws a 400 naming the field when a request body date-time doesn't parse. */
  public static void throwIfInvalidDateTime(InvalidFormatException e) {
    // Date: v1 classes mapped into v2 bodies, such as TaskApiFilter.
    Class<?> type = e.getTargetType();
    if (type != OffsetDateTime.class && type != Date.class) {
      return;
    }
    StringBuilder field = new StringBuilder();
    for (JsonMappingException.Reference ref : e.getPath()) {
      if (ref.getFieldName() == null) {
        field.append('[').append(ref.getIndex()).append(']');
      } else {
        field.append(field.length() == 0 ? "" : ".").append(ref.getFieldName());
      }
    }
    throw new PlatformServiceException(
        BAD_REQUEST,
        String.format(
            "Invalid value for '%s': expected a date-time such as 2022-12-12T13:07:18Z", field));
  }

  public static List<String> parametersToList(String collectionFormat, String[] values) {
    List<String> params = new ArrayList<>();

    if (values == null) {
      return params;
    }

    if (values.length >= 1 && collectionFormat.equals("multi")) {
      params.addAll(Arrays.asList(values));
    } else {
      collectionFormat =
          (collectionFormat == null || collectionFormat.isEmpty()
              ? "csv"
              : collectionFormat); // default: csv

      String delimiter = ",";

      switch (collectionFormat) {
        case "csv":
          {
            delimiter = ",";
            break;
          }
        case "ssv":
          {
            delimiter = " ";
            break;
          }
        case "tsv":
          {
            delimiter = "\t";
            break;
          }
        case "pipes":
          {
            delimiter = "|";
            break;
          }
      }

      params = Arrays.asList(values[0].split(delimiter));
    }

    return params;
  }

  public static String parameterToString(Object param) {
    if (param == null) {
      return "";
    } else if (param instanceof Date) {
      return formatDatetime((Date) param);
    } else if (param instanceof Collection) {
      StringBuilder b = new StringBuilder();
      for (Object o : (Collection) param) {
        if (b.length() > 0) {
          b.append(",");
        }
        b.append(String.valueOf(o));
      }

      return b.toString();
    } else {
      return String.valueOf(param);
    }
  }

  public static String formatDatetime(Date date) {
    return new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSSXXX", Locale.ROOT).format(date);
  }
}

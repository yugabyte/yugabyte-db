// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.PipedInputStream;
import java.io.PipedOutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.time.Duration;
import java.util.*;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.ExecutionException;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import javax.annotation.Nullable;
import lombok.Getter;
import lombok.ToString;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.lang3.RandomStringUtils;
import org.apache.pekko.Done;
import org.apache.pekko.stream.Materializer;
import org.apache.pekko.stream.javadsl.Sink;
import org.apache.pekko.stream.javadsl.Source;
import org.apache.pekko.util.ByteString;
import play.libs.Json;
import play.libs.ws.SourceBodyWritable;
import play.libs.ws.WSClient;
import play.libs.ws.WSRequest;
import play.libs.ws.WSResponse;
import play.mvc.Http;

/** Helper class API specific stuff */
@Singleton
@Slf4j
public class ApiHelper {

  private static final Duration DEFAULT_GET_REQUEST_TIMEOUT = Duration.ofSeconds(10);
  private static Pattern FILENAME_PATTERN = Pattern.compile(".*filename=\"([^\"]+)\".*");

  @Getter(onMethod_ = {@VisibleForTesting})
  private final WSClient wsClient;

  private final Materializer materializer;

  @Inject
  public ApiHelper(WSClient wsClient, Materializer materializer) {
    this.wsClient = wsClient;
    this.materializer = materializer;
  }

  @Getter
  @ToString
  /** Response class for HTTP requests. */
  public static class HttpResponse {
    private final String url;
    private final int status;
    private final JsonNode body;

    private HttpResponse(String url, int status, JsonNode body) {
      this.url = url;
      this.status = status;
      this.body = body;
    }

    public JsonNode getBodyOrThrow() {
      if (status >= 200 && status < 300) {
        return body;
      }
      throw new PlatformServiceException(
          status, String.format("HTTP request to %s failed with status %d", url, status));
    }
  }

  // Common helper method to create WSRequest with headers.
  private WSRequest requestWithHeaders(
      String url,
      @Nullable Map<String, String> headers,
      @Nullable Map<String, String> queryParams,
      @Nullable Duration timeout) {
    WSRequest request = wsClient.url(url);
    request.setFollowRedirects(true);
    if (timeout != null && timeout.compareTo(Duration.ZERO) > 0) {
      request.setRequestTimeout(timeout);
    }
    if (MapUtils.isNotEmpty(headers)) {
      for (Map.Entry<String, String> entry : headers.entrySet()) {
        request.addHeader(entry.getKey(), entry.getValue());
      }
    }
    if (MapUtils.isNotEmpty(queryParams)) {
      for (Map.Entry<String, String> entry : queryParams.entrySet()) {
        request.addQueryParameter(entry.getKey(), entry.getValue());
      }
    }
    return request;
  }

  // Common helper method to invoke the processor function.
  private HttpResponse handleHttpRequest(
      WSRequest request, Function<WSRequest, CompletionStage<WSResponse>> processor) {
    return handleHttpRequest(request, processor, true);
  }

  private HttpResponse handleHttpRequest(
      WSRequest request,
      Function<WSRequest, CompletionStage<WSResponse>> processor,
      boolean logUnparsableBody) {
    CompletionStage<HttpResponse> responsePromise =
        processor
            .apply(request)
            .thenApply(
                r -> {
                  JsonNode body = Json.newObject();
                  try {
                    body = Json.parse(r.getBody());
                  } catch (RuntimeException e) {
                    // Suppress and report as HTTP status.
                    if (logUnparsableBody) {
                      log.warn(
                          "Unexpected exception while parsing response body {} from {} - {}",
                          r.getBody(),
                          request.getUrl(),
                          e.getMessage());
                    } else {
                      // The parser's message can quote the body.
                      log.warn(
                          "Unexpected exception while parsing response body from {} - {}",
                          request.getUrl(),
                          e.getClass().getSimpleName());
                    }
                  }
                  return new HttpResponse(request.getUrl(), r.getStatus(), body);
                });
    try {
      return responsePromise.toCompletableFuture().get();
    } catch (Exception e) {
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
    }
  }

  public HttpResponse postHttpRequest(
      String url,
      JsonNode data,
      @Nullable Map<String, String> headers,
      @Nullable Duration timeout) {
    return handleHttpRequest(
        requestWithHeaders(url, headers, null /* queryParams */, timeout), r -> r.post(data));
  }

  public boolean postRequest(String url, @Nullable Map<String, String> headers) {
    try {
      return requestWithHeaders(url, headers, null /* queryParams */, null /* timeout */)
          .execute("POST")
          .thenApply(wsResponse -> wsResponse.getStatus() == 200)
          .toCompletableFuture()
          .get();
    } catch (Exception e) {
      log.error("POST request to {} failed: {}", url, e.getMessage());
      return false;
    }
  }

  public JsonNode postRequest(String url, JsonNode data, @Nullable Map<String, String> headers) {
    return handleHttpRequest(
            requestWithHeaders(url, headers, null /* queryParams */, null /* timeout */),
            r -> r.post(data))
        .getBodyOrThrow();
  }

  public JsonNode postRequestEncodedData(
      String url, String encodedData, @Nullable Map<String, String> headers) {
    return handleHttpRequest(
            requestWithHeaders(url, headers, null /* queryParams */, null /* timeout */),
            r -> r.post(encodedData))
        .getBodyOrThrow();
  }

  public JsonNode postWithoutBody(
      String url, Map<String, String> headers, Map<String, String> params) {
    return handleHttpRequest(
            requestWithHeaders(url, headers, params, null /* timeout */), r -> r.post(""))
        .getBodyOrThrow();
  }

  /**
   * POST binary body and stream response body to the consumer. Does not buffer the full response in
   * memory. Throws on non-2xx or on failure. The consumer must read from the stream; the stream is
   * closed after the consumer returns (or on exception).
   */
  public void postBinaryRequest(
      String url,
      byte[] body,
      String contentType,
      @Nullable Map<String, String> headers,
      @Nullable Duration timeout,
      Consumer<InputStream> bodyStreamConsumer) {
    WSRequest request = requestWithHeaders(url, headers, null /* queryParams */, timeout);
    request.setBody(new SourceBodyWritable(Source.single(ByteString.fromArray(body)), contentType));
    try {
      CompletionStage<WSResponse> futureResponse = request.setMethod("POST").stream();
      WSResponse response = futureResponse.toCompletableFuture().get();
      if (response.getStatus() < 200 || response.getStatus() >= 300) {
        throw new PlatformServiceException(
            response.getStatus(),
            String.format(
                "HTTP request to %s failed with status %d %s:\n%s",
                url, response.getStatus(), response.getStatusText(), response.getBody()));
      }
      Source<ByteString, ?> responseBody = response.getBodyAsSource();
      PipedInputStream pis = new PipedInputStream();
      PipedOutputStream pos = new PipedOutputStream(pis);
      responseBody
          .runWith(
              Sink.foreach(
                  bs -> {
                    try {
                      pos.write(bs.toArray());
                    } catch (IOException e) {
                      throw new RuntimeException(e);
                    }
                  }),
              materializer)
          .whenComplete(
              (v, e) -> {
                try {
                  pos.close();
                } catch (IOException ignored) {
                  // signal EOF to reader
                }
              });
      try {
        bodyStreamConsumer.accept(pis);
      } finally {
        try {
          pis.close();
        } catch (IOException ignored) {
        }
      }
    } catch (ExecutionException e) {
      Throwable cause = e.getCause();
      if (cause instanceof RuntimeException) {
        throw (RuntimeException) cause;
      }
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, cause.getMessage());
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
    } catch (PlatformServiceException e) {
      throw e;
    } catch (Exception e) {
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
    }
  }

  public HttpResponse putHttpRequest(
      String url,
      JsonNode data,
      @Nullable Map<String, String> headers,
      @Nullable Duration timeout) {
    return handleHttpRequest(
        requestWithHeaders(url, headers, null /* queryParams */, timeout), r -> r.put(data));
  }

  public File downloadFile(String url, Map<String, String> headers, File targetDirectory) {
    WSRequest request =
        requestWithHeaders(url, headers, null /* queryParams */, null /* timeout */);
    request.setFollowRedirects(true);

    // Make the request
    CompletionStage<WSResponse> futureResponse = request.setMethod("GET").stream();

    CompletionStage<File> downloadedFile =
        futureResponse.thenCompose(
            res -> {
              if (res.getStatus() != Http.Status.OK) {
                throw new RuntimeException(
                    "Request to "
                        + url
                        + " failed with status "
                        + res.getStatus()
                        + " "
                        + res.getStatusText());
              }

              Source<ByteString, ?> responseBody = res.getBodyAsSource();

              String filename = null;
              Optional<String> contentDisposition = res.getSingleHeader("Content-Disposition");
              if (contentDisposition.isPresent()) {
                Matcher matcher = FILENAME_PATTERN.matcher(contentDisposition.get());
                if (matcher.matches()) {
                  filename = matcher.group(1);
                }
              }
              if (filename == null) {
                filename =
                    String.format(
                        "attachment.%s", RandomStringUtils.insecure().nextAlphanumeric(8));
              }

              File file = targetDirectory.toPath().resolve(filename).toFile();
              try {
                FileOutputStream outputStream = new FileOutputStream(file);
                // The sink that writes to the output stream
                Sink<ByteString, CompletionStage<Done>> outputWriter =
                    Sink.foreach(bytes -> outputStream.write(bytes.toArray()));

                // materialize and run the stream
                CompletionStage<File> result =
                    responseBody
                        .runWith(outputWriter, materializer)
                        .whenComplete(
                            (value, error) -> {
                              // Close the output stream whether there was an error or not
                              try {
                                outputStream.close();
                              } catch (IOException e) {
                                log.warn("Failed to close output stream to the file " + file, e);
                              }
                            })
                        .thenApply(v -> file);
                return result;
              } catch (FileNotFoundException e) {
                throw new RuntimeException("Failed to write response to a file " + file, e);
              }
            });

    try {
      return downloadedFile.toCompletableFuture().get();
    } catch (InterruptedException | ExecutionException e) {
      throw new RuntimeException("Failed to download file from " + url, e);
    }
  }

  public JsonNode putRequest(String url, JsonNode data) {
    return putRequest(url, data, null);
  }

  public JsonNode putRequest(String url, JsonNode data, @Nullable Map<String, String> headers) {
    return putHttpRequest(url, data, headers).getBodyOrThrow();
  }

  /**
   * Unlike {@link #putRequest}, keeps the response body on a non-2xx status so the caller can
   * report what the remote service actually said instead of just its status code.
   */
  public HttpResponse putHttpRequest(
      String url, JsonNode data, @Nullable Map<String, String> headers) {
    return handleHttpRequest(
        requestWithHeaders(url, headers, null /* queryParams */, null /* timeout */),
        r -> r.put(data));
  }

  /** See {@link #putHttpRequest} for why this returns the response rather than the body. */
  public HttpResponse getHttpRequest(
      String url, @Nullable Map<String, String> headers, @Nullable Map<String, String> params) {
    return handleHttpRequest(
        requestWithHeaders(url, headers, params, null /* timeout */), WSRequest::get);
  }

  /** See {@link #putHttpRequest} for why this returns the response rather than the body. */
  public HttpResponse deleteHttpRequest(String url, @Nullable Map<String, String> headers) {
    return handleHttpRequest(
        requestWithHeaders(url, headers, null /* queryParams */, null /* timeout */),
        WSRequest::delete);
  }

  // Helper method to create URL object for a given web page string.
  @VisibleForTesting
  URL getUrl(String url) {
    try {
      return new URL(url);
    } catch (Exception e) {
      log.error("Invalid url: {} - {}", url, e.getMessage());
      return null;
    }
  }

  // Helper function to get the full body of the webpage via an http request to the given url.
  public String getBody(String url) {
    return getBody(url, new HashMap<>(), DEFAULT_GET_REQUEST_TIMEOUT);
  }

  private String getBody(
      String url, @Nullable Map<String, String> headers, @Nullable Duration timeout) {
    WSRequest request = requestWithHeaders(url, headers, null /* queryParams */, timeout);
    CompletionStage<String> jsonPromise = request.get().thenApply(WSResponse::getBody);
    String pageText = null;
    try {
      pageText = jsonPromise.toCompletableFuture().get();
    } catch (Exception e) {
      pageText = e.getMessage();
      log.error("Error occurred", e);
    }
    return pageText;
  }

  // API to get the header response for a http request to the given url.
  public ObjectNode getHeaderStatus(String url) {
    ObjectNode objNode = Json.newObject();
    try {
      URL urlObj = getUrl(url);
      if (urlObj != null) {
        objNode.put("status", ((HttpURLConnection) urlObj.openConnection()).getResponseMessage());
      } else {
        objNode.put("status", "Could not connect to URL " + url);
      }
    } catch (Exception e) {
      objNode.put("status", e.getMessage());
    }

    return objNode;
  }

  public HttpResponse getHttpRequest(
      String url,
      @Nullable Map<String, String> headers,
      @Nullable Map<String, String> queryParams,
      @Nullable Duration timeout) {
    return handleHttpRequest(requestWithHeaders(url, headers, queryParams, timeout), r -> r.get());
  }

  public JsonNode getRequest(String url) {
    return getRequest(url, null);
  }

  public JsonNode getRequest(String url, @Nullable Map<String, String> headers) {
    return getRequest(url, headers, null);
  }

  public JsonNode getRequest(
      String url, @Nullable Map<String, String> headers, @Nullable Map<String, String> params) {
    return getRequest(url, headers, params, null);
  }

  public JsonNode getRequest(
      String url,
      @Nullable Map<String, String> headers,
      @Nullable Map<String, String> queryParams,
      @Nullable Duration timeout) {
    return getHttpRequest(url, headers, queryParams, timeout).getBodyOrThrow();
  }

  /**
   * Same as {@link #getRequest(String)}, but a response body that doesn't parse is not logged, for
   * responses that hold data such as users' query text.
   */
  public JsonNode getRequestWithoutLoggingBody(String url) {
    return handleHttpRequest(
            requestWithHeaders(url, null /* headers */, null /* queryParams */, null /* timeout */),
            WSRequest::get,
            false /* logUnparsableBody */)
        .getBodyOrThrow();
  }

  public HttpResponse deleteHttpRequest(
      String url, @Nullable Map<String, String> headers, @Nullable Map<String, String> params) {
    return deleteHttpRequest(url, headers, params, null /* timeout */);
  }

  public HttpResponse deleteHttpRequest(
      String url,
      @Nullable Map<String, String> headers,
      @Nullable Map<String, String> params,
      @Nullable Duration timeout) {
    return handleHttpRequest(requestWithHeaders(url, headers, params, timeout), r -> r.delete());
  }

  public JsonNode deleteRequest(String url) {
    return deleteRequest(url, null);
  }

  public JsonNode deleteRequest(String url, @Nullable Map<String, String> headers) {
    return deleteRequest(url, headers, new HashMap<>());
  }

  public JsonNode deleteRequest(
      String url, @Nullable Map<String, String> headers, @Nullable Map<String, String> params) {
    return deleteHttpRequest(url, headers, params).getBodyOrThrow();
  }

  public String buildUrl(String baseUrl, @Nullable Map<String, String[]> queryParams) {
    if (MapUtils.isNotEmpty(queryParams)) {
      StringBuilder requestUrlBuilder = new StringBuilder(baseUrl);
      requestUrlBuilder.append("?");
      int paramsIdx = 0;
      for (Map.Entry<String, String[]> entry : queryParams.entrySet()) {
        if (paramsIdx > 0) {
          requestUrlBuilder.append("&");
        }
        requestUrlBuilder.append(entry.getKey()).append("=").append(entry.getValue()[0]);
        paramsIdx++;
      }
      return requestUrlBuilder.toString();
    }
    return baseUrl;
  }

  public String replaceProxyLinks(String responseBody, UUID universeUUID, String proxyAddr) {
    String prefix = String.format("/universes/%s/proxy/%s/", universeUUID.toString(), proxyAddr);
    return responseBody
        .replaceAll("src='/", String.format("src='%s", prefix))
        .replaceAll("src=\"/", String.format("src=\"%s", prefix))
        .replaceAll("href=\"/", String.format("href=\"%s", prefix))
        .replaceAll("href='/", String.format("href='%s", prefix))
        .replaceAll("http://", String.format("/universes/%s/proxy/", universeUUID.toString()));
  }

  public HttpResponse multipartHttpRequest(
      String url,
      @Nullable Map<String, String> headers,
      List<Http.MultipartFormData.Part<Source<ByteString, ?>>> partsList) {
    WSRequest request = wsClient.url(url);
    headers.forEach(request::addHeader);
    return handleHttpRequest(request, r -> r.post(Source.from(partsList)));
  }

  public JsonNode multipartRequest(
      String url,
      @Nullable Map<String, String> headers,
      List<Http.MultipartFormData.Part<Source<ByteString, ?>>> partsList) {
    return multipartHttpRequest(url, headers, partsList).getBodyOrThrow();
  }

  public CompletionStage<WSResponse> getSimpleRequest(
      String url, @Nullable Map<String, String> headers) {
    return requestWithHeaders(url, headers, null /* queryParams */, null /* timeout */).get();
  }

  public void closeClient() {
    if (this.wsClient != null) {
      try {
        this.wsClient.close();
      } catch (IOException e) {
        log.warn("Exception while closing wsClient. Ignored.", e);
      }
    }
  }
}

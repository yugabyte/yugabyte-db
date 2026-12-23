// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.base.Throwables;
import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.kms.EncryptionAtRestManager;
import com.yugabyte.yw.common.kms.KmsKeyCheckRunner;
import com.yugabyte.yw.common.kms.KmsKeyCheckRunner.KmsNotAnsweringException;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.KmsConfig;
import com.yugabyte.yw.models.KmsHistory;
import com.yugabyte.yw.models.KmsHistoryId;
import com.yugabyte.yw.models.Universe;
import java.time.Duration;
import java.util.Base64;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeoutException;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.time.DurationFormatUtils;

/**
 * Precheck that fails the task if YBA cannot get the active universe key from KMS. It skips the key
 * cache, so a lost KMS access shows up before any master stops without the key.
 */
@Slf4j
public class CheckUniverseKeyInKms extends AbstractTaskBase {

  private final EncryptionAtRestManager keyManager;
  private final KmsKeyCheckRunner kmsKeyCheckRunner;

  public static class Params extends UniverseTaskParams {}

  @Inject
  protected CheckUniverseKeyInKms(
      BaseTaskDependencies baseTaskDependencies,
      EncryptionAtRestManager keyManager,
      KmsKeyCheckRunner kmsKeyCheckRunner) {
    super(baseTaskDependencies);
    this.keyManager = keyManager;
    this.kmsKeyCheckRunner = kmsKeyCheckRunner;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    UUID universeUUID = taskParams().getUniverseUUID();
    // The same rows the precheck gate counts.
    if (KmsHistory.countUniverseKeysWithActiveMasterKey(universeUUID) == 0) {
      log.info("No universe key for universe {}, skipping KMS check", universeUUID);
      return;
    }
    // The key the push fetches from KMS: the active row at any re-encryption count.
    KmsHistory key =
        KmsHistory.getActiveHistory(universeUUID, KmsHistoryId.TargetType.UNIVERSE_KEY);
    // SetUniverseKey treats an active key with no keyRef as no key.
    if (key == null || StringUtils.isEmpty(key.getUuid().keyRef)) {
      log.info("No active universe key for universe {}, skipping KMS check", universeUUID);
      return;
    }
    KmsConfig kmsConfig = KmsConfig.get(key.getConfigUuid());
    if (kmsConfig == null) {
      throw new RuntimeException(
          String.format(
              "YBA cannot get the universe key: KMS config %s is missing. To skip this check,"
                  + " set the universe runtime flag %s to false.",
              key.getConfigUuid(), UniverseConfKeys.kmsUniverseKeyPrecheckEnabled.getKey()));
    }
    byte[] keyRef = Base64.getDecoder().decode(key.getUuid().keyRef);
    Duration timeout =
        confGetter.getConfForScope(
            Universe.getOrBadRequest(universeUUID), UniverseConfKeys.kmsUniverseKeyPrecheckTimeout);
    // Ebean models are not thread-safe, so the call on the pool thread gets plain values.
    String keyProvider = kmsConfig.getKeyProvider().name();
    UUID configUUID = kmsConfig.getConfigUUID();
    ObjectNode encryptionContext =
        key.getEncryptionContext() == null ? null : key.getEncryptionContext().deepCopy();
    String cause = "KMS returned no key, see the YBA log";
    Exception kmsError = null;
    byte[] keyVal = null;
    try {
      keyVal =
          kmsKeyCheckRunner.call(
              configUUID,
              () ->
                  keyManager
                      .getServiceInstance(keyProvider)
                      .retrieveKeyFromKms(universeUUID, configUUID, keyRef, encryptionContext),
              timeout);
    } catch (TimeoutException e) {
      throw new RuntimeException(
          String.format(
              "KMS config '%s' did not return the universe key within %s. Restore KMS access, or"
                  + " raise the universe runtime flag %s. To skip this check, set the universe"
                  + " runtime flag %s to false.",
              kmsConfig.getName(),
              DurationFormatUtils.formatDurationWords(timeout.toMillis(), true, true),
              UniverseConfKeys.kmsUniverseKeyPrecheckTimeout.getKey(),
              UniverseConfKeys.kmsUniverseKeyPrecheckEnabled.getKey()),
          e);
    } catch (KmsNotAnsweringException e) {
      throw new RuntimeException(
          String.format(
              "KMS config '%s' is not answering: %s. Restore KMS access. If these calls stay"
                  + " stuck after that, restart YBA. To skip this check, set the universe runtime"
                  + " flag %s to false.",
              kmsConfig.getName(),
              e.getMessage(),
              UniverseConfKeys.kmsUniverseKeyPrecheckEnabled.getKey()),
          e);
    } catch (RejectedExecutionException e) {
      throw new RuntimeException(
          String.format(
              "Too many KMS universe key checks are waiting for KMS (yb.%s.max_threads), try again"
                  + " later. To skip this check, set the universe runtime flag %s to false.",
              KmsKeyCheckRunner.POOL_NAME, UniverseConfKeys.kmsUniverseKeyPrecheckEnabled.getKey()),
          e);
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      throw new CancellationException("Interrupted while waiting for KMS");
    } catch (Exception e) {
      log.error("Failed to get universe key from KMS for universe {}", universeUUID, e);
      kmsError = e;
      Throwable rootCause = Throwables.getRootCause(e);
      cause =
          rootCause.getMessage() != null
              ? rootCause.getMessage()
              : rootCause.getClass().getSimpleName();
    }
    if (keyVal == null) {
      throw new RuntimeException(
          String.format(
              "YBA cannot get the universe key from KMS config '%s': %s. Restore KMS"
                  + " access before running this task, or restarted masters will not get the key."
                  + " To skip this check, set the universe runtime flag %s to false.",
              kmsConfig.getName(), cause, UniverseConfKeys.kmsUniverseKeyPrecheckEnabled.getKey()),
          kmsError);
    }
    log.info(
        "Got the universe key from KMS config '{}' for universe {}",
        kmsConfig.getName(),
        universeUUID);
  }
}

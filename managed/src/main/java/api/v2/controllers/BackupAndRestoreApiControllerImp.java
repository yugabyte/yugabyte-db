// Copyright (c) YugabyteDB, Inc.

package api.v2.controllers;

import api.v2.handlers.BackupAndRestoreHandler;
import api.v2.models.Backup;
import api.v2.models.BackupCreateSpec;
import api.v2.models.BackupPagedQuerySpec;
import api.v2.models.BackupPagedResp;
import api.v2.models.GflagMetadata;
import api.v2.models.IncrementalBackupPagedQuerySpec;
import api.v2.models.IncrementalBackupPagedResp;
import api.v2.models.Restore;
import api.v2.models.RestoreCreateSpec;
import api.v2.models.RestoreKeyspacePagedQuerySpec;
import api.v2.models.RestoreKeyspacePagedResp;
import api.v2.models.RestorePagedQuerySpec;
import api.v2.models.RestorePagedResp;
import api.v2.models.YBATask;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import java.util.List;
import java.util.UUID;
import play.mvc.Http;

public class BackupAndRestoreApiControllerImp extends BackupAndRestoreApiControllerImpInterface {

  private final BackupAndRestoreHandler handler;

  @Inject
  public BackupAndRestoreApiControllerImp(
      AuditService auditService,
      Config config,
      GFlagsAuditHandler gFlagsAuditHandler,
      BackupAndRestoreHandler handler) {
    super(auditService, config, gFlagsAuditHandler);
    this.handler = handler;
  }

  @Override
  public List<GflagMetadata> listYbcGflagsMetadata(Http.Request request) throws Exception {
    return handler.listYbcGflagsMetadata();
  }

  @Override
  public BackupPagedResp pageListBackups(
      Http.Request request, UUID cUUID, BackupPagedQuerySpec backupPagedQuerySpec)
      throws Exception {
    return handler.pageListBackups(cUUID, backupPagedQuerySpec);
  }

  @Override
  public Backup getBackup(Http.Request request, UUID cUUID, UUID bUUID) throws Exception {
    return handler.getBackup(cUUID, bUUID);
  }

  @Override
  public YBATask createBackup(Http.Request request, UUID cUUID, BackupCreateSpec backupCreateSpec)
      throws Exception {
    return handler.createBackup(cUUID, backupCreateSpec);
  }

  @Override
  public YBATask deleteBackup(Http.Request request, UUID cUUID, UUID bUUID, UUID storageConfigUuid)
      throws Exception {
    return handler.deleteBackup(cUUID, bUUID, storageConfigUuid);
  }

  @Override
  public IncrementalBackupPagedResp pageListIncrementalBackups(
      Http.Request request,
      UUID cUUID,
      UUID bUUID,
      IncrementalBackupPagedQuerySpec incrementalBackupPagedQuerySpec)
      throws Exception {
    return handler.pageListIncrementalBackups(cUUID, bUUID, incrementalBackupPagedQuerySpec);
  }

  @Override
  public YBATask createRestore(
      Http.Request request, UUID cUUID, RestoreCreateSpec restoreCreateSpec) throws Exception {
    return handler.createRestore(cUUID, restoreCreateSpec);
  }

  @Override
  public Restore getRestore(Http.Request request, UUID cUUID, UUID rUUID) throws Exception {
    return handler.getRestore(cUUID, rUUID);
  }

  @Override
  public RestorePagedResp pageListRestores(
      Http.Request request, UUID cUUID, RestorePagedQuerySpec restorePagedQuerySpec)
      throws Exception {
    return handler.pageListRestores(cUUID, restorePagedQuerySpec);
  }

  @Override
  public RestoreKeyspacePagedResp pageListRestoreKeyspaces(
      Http.Request request,
      UUID cUUID,
      UUID rUUID,
      RestoreKeyspacePagedQuerySpec restoreKeyspacePagedQuerySpec)
      throws Exception {
    return handler.pageListRestoreKeyspaces(cUUID, rUUID, restoreKeyspacePagedQuerySpec);
  }
}

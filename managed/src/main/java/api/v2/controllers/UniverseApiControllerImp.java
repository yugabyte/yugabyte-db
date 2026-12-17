// Copyright (c) YugabyteDB, Inc.

package api.v2.controllers;

import static play.mvc.Results.ok;

import api.v2.handlers.UniverseManagementHandler;
import api.v2.handlers.UniverseUpgradesManagementHandler;
import api.v2.models.AttachUniverseSpec;
import api.v2.models.CheckResizeOptionsResp;
import api.v2.models.CheckResizeOptionsSpec;
import api.v2.models.CleanupCollectionInfo;
import api.v2.models.ClusterAddSpec;
import api.v2.models.CollectFilesRequest;
import api.v2.models.CollectFilesResponse;
import api.v2.models.ConfigureMetricsExportSpec;
import api.v2.models.DetachUniverseSpec;
import api.v2.models.ExportTelemetryConfigSpec;
import api.v2.models.RunScriptRequest;
import api.v2.models.RunScriptResponse;
import api.v2.models.Universe;
import api.v2.models.UniverseCertRotateSpec;
import api.v2.models.UniverseCreateSpec;
import api.v2.models.UniverseCrossCloudFederationSpec;
import api.v2.models.UniverseDeleteSpec;
import api.v2.models.UniverseEditEncryptionInTransit;
import api.v2.models.UniverseEditGFlags;
import api.v2.models.UniverseEditKubernetesOverrides;
import api.v2.models.UniverseEditSpec;
import api.v2.models.UniverseOperatorImportReq;
import api.v2.models.UniversePagedQuerySpec;
import api.v2.models.UniversePagedResp;
import api.v2.models.UniverseQueryLogsExport;
import api.v2.models.UniverseResizeNodes;
import api.v2.models.UniverseResourceDetails;
import api.v2.models.UniverseResourcesPerProvider;
import api.v2.models.UniverseRestart;
import api.v2.models.UniverseResumeCanaryUpgrade;
import api.v2.models.UniverseRollbackUpgradeReq;
import api.v2.models.UniverseSoftwareUpgradeFinalize;
import api.v2.models.UniverseSoftwareUpgradeFinalizeInfo;
import api.v2.models.UniverseSoftwareUpgradePrecheckReq;
import api.v2.models.UniverseSoftwareUpgradePrecheckResp;
import api.v2.models.UniverseSoftwareUpgradeStart;
import api.v2.models.UniverseSpec;
import api.v2.models.UniverseSystemdEnableStart;
import api.v2.models.UniverseThirdPartySoftwareUpgradeStart;
import api.v2.models.UniverseUpdateProxyConfig;
import api.v2.models.UniverseVMImageUpgradeSpec;
import api.v2.models.UniverseValidateKubernetesOverrides;
import api.v2.models.YBATask;
import api.v2.models.YBAValidationResponse;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import com.yugabyte.yw.models.Audit;
import java.io.InputStream;
import java.util.UUID;
import play.mvc.Http;
import play.mvc.Http.Request;
import play.mvc.Result;

public class UniverseApiControllerImp extends UniverseApiControllerImpInterface {
  private final UniverseManagementHandler universeHandler;
  private final UniverseUpgradesManagementHandler universeUpgradeHandler;

  @Inject
  public UniverseApiControllerImp(
      AuditService auditService,
      Config config,
      GFlagsAuditHandler gFlagsAuditHandler,
      UniverseManagementHandler universeHandler,
      UniverseUpgradesManagementHandler universeUpgradeHandler) {
    super(auditService, config, gFlagsAuditHandler);
    this.universeHandler = universeHandler;
    this.universeUpgradeHandler = universeUpgradeHandler;
  }

  @Override
  public Result getUniverseHttp(Http.Request request, UUID cUUID, UUID uniUUID) throws Exception {
    Universe universe = getUniverse(request, cUUID, uniUUID);
    omitAdminPasswords(universe);
    return redactedOk(universe);
  }

  @Override
  public Universe getUniverse(Request request, UUID cUUID, UUID uniUUID) throws Exception {
    return universeHandler.getUniverse(cUUID, uniUUID);
  }

  @Override
  public Result pageListUniversesHttp(
      Http.Request request, UUID cUUID, UniversePagedQuerySpec universePagedQuerySpec)
      throws Exception {
    UniversePagedResp page = pageListUniverses(request, cUUID, universePagedQuerySpec);
    page.getEntities().forEach(UniverseApiControllerImp::omitAdminPasswords);
    return redactedOk(page);
  }

  @Override
  public UniversePagedResp pageListUniverses(
      Request request, UUID cUUID, UniversePagedQuerySpec universePagedQuerySpec) throws Exception {
    return universeHandler.pageListUniverses(cUUID, universePagedQuerySpec);
  }

  // The generated getUniverseHttp and pageListUniversesHttp serialize the universe unredacted,
  // gflags included. Redact it the way PlatformResults.withData redacts v1 universe responses.
  private Result redactedOk(Object response) {
    return ok(
        RedactingService.filterSecretFields(mapper.valueToTree(response), RedactionTarget.APIS));
  }

  // The admin passwords are writeOnly in the v2 schema, and the v1 rules in redactedOk match them
  // only by their v1 names, ysqlPassword and ycqlPassword.
  private static void omitAdminPasswords(Universe universe) {
    UniverseSpec spec = universe.getSpec();
    if (spec == null) {
      return;
    }
    if (spec.getYsql() != null) {
      spec.getYsql().setPassword(null);
    }
    if (spec.getYcql() != null) {
      spec.getYcql().setPassword(null);
    }
  }

  @Override
  public YBATask createUniverse(Request request, UUID cUUID, UniverseCreateSpec universeSpec)
      throws Exception {
    return universeHandler.createUniverse(request, cUUID, universeSpec);
  }

  @Override
  public YBATask editUniverse(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UniverseEditSpec universeEditSpec,
      Boolean runOnlyPrechecks)
      throws Exception {
    return universeHandler.editUniverse(
        request, cUUID, uniUUID, universeEditSpec, runOnlyPrechecks);
  }

  @Override
  public YBATask addCluster(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      ClusterAddSpec clusterAddSpec,
      Boolean runOnlyPrechecks)
      throws Exception {
    return universeHandler.addCluster(request, cUUID, uniUUID, clusterAddSpec, runOnlyPrechecks);
  }

  @Override
  public YBATask deleteCluster(
      Request request, UUID cUUID, UUID uniUUID, UUID clsUUID, Boolean forceDelete)
      throws Exception {
    return universeHandler.deleteReadReplicaCluster(cUUID, uniUUID, clsUUID, forceDelete);
  }

  @Override
  public YBATask editGFlags(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UniverseEditGFlags universeEditGFlags,
      Boolean runOnlyPrechecks)
      throws Exception {
    return universeUpgradeHandler.editGFlags(
        request, cUUID, uniUUID, universeEditGFlags, runOnlyPrechecks);
  }

  @Override
  public YBATask editVMImage(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UniverseVMImageUpgradeSpec universeVMImageUpgradeSpec,
      Boolean runOnlyPrechecks)
      throws Exception {
    return universeUpgradeHandler.vmImageUpgrade(
        request, cUUID, uniUUID, universeVMImageUpgradeSpec, runOnlyPrechecks);
  }

  @Override
  public YBATask deleteUniverse(
      Request request, UUID cUUID, UUID uniUUID, UniverseDeleteSpec universeDeleteSpec)
      throws Exception {
    return universeHandler.deleteUniverse(cUUID, uniUUID, universeDeleteSpec);
  }

  @Override
  public YBATask startSoftwareUpgrade(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UniverseSoftwareUpgradeStart uniUpgrade,
      Boolean runOnlyPrechecks)
      throws Exception {
    return universeUpgradeHandler.startSoftwareUpgrade(
        request, cUUID, uniUUID, uniUpgrade, runOnlyPrechecks);
  }

  @Override
  public YBATask finalizeSoftwareUpgrade(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      Boolean runOnlyPrechecks,
      UniverseSoftwareUpgradeFinalize finalizeInfo)
      throws Exception {
    return universeUpgradeHandler.finalizeSoftwareUpgrade(
        request, cUUID, uniUUID, finalizeInfo, runOnlyPrechecks);
  }

  @Override
  public UniverseSoftwareUpgradeFinalizeInfo getFinalizeSoftwareUpgradeInfo(
      Request request, UUID cUUID, UUID uniUUID) throws Exception {
    return universeUpgradeHandler.getSoftwareUpgradeFinalizeInfo(cUUID, uniUUID);
  }

  @Override
  public YBATask startThirdPartySoftwareUpgrade(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      Boolean runOnlyPrechecks,
      UniverseThirdPartySoftwareUpgradeStart uniUpgrade)
      throws Exception {
    return universeUpgradeHandler.startThirdPartySoftwareUpgrade(
        request, cUUID, uniUUID, uniUpgrade, runOnlyPrechecks);
  }

  @Override
  public YBATask rollbackSoftwareUpgrade(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      Boolean runOnlyPrechecks,
      UniverseRollbackUpgradeReq req)
      throws Exception {
    return universeUpgradeHandler.rollbackSoftwareUpgrade(
        request, cUUID, uniUUID, req, runOnlyPrechecks);
  }

  @Override
  public YBATask resumeCanarySoftwareUpgrade(
      Request request, UUID cUUID, UUID uniUUID, UniverseResumeCanaryUpgrade req) throws Exception {
    return universeUpgradeHandler.resumeCanarySoftwareUpgrade(cUUID, uniUUID, req);
  }

  @Override
  public UniverseSoftwareUpgradePrecheckResp precheckSoftwareUpgrade(
      Request request, UUID cUUID, UUID uniUUID, UniverseSoftwareUpgradePrecheckReq req)
      throws Exception {
    return universeUpgradeHandler.precheckSoftwareUpgrade(cUUID, uniUUID, req);
  }

  @Override
  public YBATask restartUniverse(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      Boolean runOnlyPrechecks,
      UniverseRestart uniUpgrade)
      throws Exception {
    return universeUpgradeHandler.restartUniverse(
        request, cUUID, uniUUID, uniUpgrade, runOnlyPrechecks);
  }

  @Override
  public YBATask systemdEnable(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      Boolean runOnlyPrechecks,
      UniverseSystemdEnableStart systemd)
      throws Exception {
    return universeUpgradeHandler.systemdEnable(request, cUUID, uniUUID, systemd, runOnlyPrechecks);
  }

  @Override
  public YBATask encryptionInTransitToggle(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UniverseEditEncryptionInTransit spec,
      Boolean runOnlyPrechecks)
      throws Exception {
    return universeUpgradeHandler.tlsToggle(request, cUUID, uniUUID, spec, runOnlyPrechecks);
  }

  @Override
  public YBATask encryptionInTransitCertRotate(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UniverseCertRotateSpec spec,
      Boolean runOnlyPrechecks)
      throws Exception {
    return universeUpgradeHandler.certRotate(request, cUUID, uniUUID, spec, runOnlyPrechecks);
  }

  @Override
  public YBATask editKubernetesOverrides(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UniverseEditKubernetesOverrides spec,
      Boolean runOnlyPrechecks)
      throws Exception {
    return universeUpgradeHandler.editKubernetesOverrides(
        request, cUUID, uniUUID, spec, runOnlyPrechecks);
  }

  @Override
  public YBAValidationResponse validateKubernetesOverrides(
      Request request, UUID cUUID, UniverseValidateKubernetesOverrides spec) throws Exception {
    return universeHandler.validateKubernetesOverrides(request, cUUID, spec);
  }

  // Overrode this method to improve response handling in clients - the Content-Disposition lets the
  // client know to handle this response as a downloaded file named "attachDetachSpec.tar.gz". Also,
  // the content type is specified as "application/gzip" to set the MIME type of the response. If we
  // were to add UI for this feature without this addition, the browser might try to display the
  // file instead of downloading it. Accessing the API through curl is fine regardless.
  @Override
  public Result detachUniverseHttp(
      Http.Request request, UUID cUUID, UUID uniUUID, DetachUniverseSpec detachUniverseSpec)
      throws Exception {
    InputStream obj = detachUniverse(request, cUUID, uniUUID, detachUniverseSpec);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            uniUUID.toString(),
            Audit.ActionType.Detach,
            request.body().asJson());
    return ok(obj)
        .withHeader("Content-Disposition", "attachment; filename=attachDetachSpec.tar.gz")
        .as("application/gzip");
  }

  @Override
  public InputStream detachUniverse(
      Request request, UUID cUUID, UUID uniUUID, DetachUniverseSpec detachUniverseSpec)
      throws Exception {
    return universeHandler.detachUniverse(request, cUUID, uniUUID, detachUniverseSpec);
  }

  @Override
  public void attachUniverse(
      Request request, UUID cUUID, UUID uniUUID, AttachUniverseSpec attachUniverseSpec)
      throws Exception {
    universeHandler.attachUniverse(request, cUUID, uniUUID, attachUniverseSpec);
  }

  @Override
  public CheckResizeOptionsResp checkResizeOptions(
      Request request, UUID cUUID, UUID uniUUID, CheckResizeOptionsSpec checkResizeOptionsSpec)
      throws Exception {
    return universeHandler.checkResizeOptions(cUUID, uniUUID, checkResizeOptionsSpec);
  }

  @Override
  public void deleteAttachDetachMetadata(Request request, UUID cUUID, UUID uniUUID)
      throws Exception {
    universeHandler.deleteAttachDetachMetadata(request, cUUID, uniUUID);
  }

  @Override
  public void rollbackDetachUniverse(
      Request request, UUID cUUID, UUID uniUUID, Boolean isForceRollback) throws Exception {
    universeHandler.rollbackDetachUniverse(request, cUUID, uniUUID, isForceRollback);
  }

  @Override
  public UniverseResourceDetails getUniverseResources(
      Request request, UUID cUUID, UniverseCreateSpec universeSpec) throws Exception {
    return universeHandler.getUniverseResources(request, cUUID, universeSpec);
  }

  @Override
  public UniverseResourcesPerProvider getUniverseResourcesPerProvider(
      Request request, UUID cUUID, UniverseCreateSpec universeSpec) throws Exception {
    return universeHandler.getUniverseResourcesPerProvider(request, cUUID, universeSpec);
  }

  @Override
  public YBATask configureQueryLogging(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      Boolean runOnlyPrechecks,
      UniverseQueryLogsExport req)
      throws Exception {
    return universeUpgradeHandler.configureQueryLogging(
        request, cUUID, uniUUID, req, runOnlyPrechecks);
  }

  @Override
  public YBATask configureMetricsExport(
      Request request, UUID cUUID, UUID uniUUID, ConfigureMetricsExportSpec req) throws Exception {
    return universeUpgradeHandler.configureMetricsExport(request, cUUID, uniUUID, req);
  }

  public YBATask configureExportTelemetryConfig(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      Boolean runOnlyPrechecks,
      ExportTelemetryConfigSpec reqBody)
      throws Exception {
    return universeUpgradeHandler.configureExportTelemetryConfig(
        request, cUUID, uniUUID, reqBody, runOnlyPrechecks);
  }

  @Override
  public api.v2.models.TelemetryConfig getExportTelemetryConfig(
      Request request, UUID cUUID, UUID uniUUID) throws Exception {
    return universeUpgradeHandler.getExportTelemetryConfig(cUUID, uniUUID);
  }

  @Override
  public YBATask operatorImportUniverse(
      Request request, UUID cUUID, UUID uniUUID, UniverseOperatorImportReq req) throws Exception {
    return universeHandler.operatorImportUniverse(request, cUUID, uniUUID, req);
  }

  @Override
  public YBATask manageCrossCloudFederation(
      Request request, UUID cUUID, UUID uniUUID, UniverseCrossCloudFederationSpec spec)
      throws Exception {
    return universeHandler.manageCrossCloudFederation(request, cUUID, uniUUID, spec);
  }

  @Override
  public void operatorImportUniversePrecheck(
      Request request, UUID cUUID, UUID uniUUID, UniverseOperatorImportReq req) throws Exception {
    universeHandler.precheckOperatorImportUniverse(request, cUUID, uniUUID, req);
  }

  @Override
  public RunScriptResponse runScript(
      Request request, UUID cUUID, UUID uniUUID, RunScriptRequest runScriptRequest)
      throws Exception {
    return universeHandler.runScript(request, cUUID, uniUUID, runScriptRequest);
  }

  @Override
  public CollectFilesResponse createFileCollection(
      Request request, UUID cUUID, UUID uniUUID, CollectFilesRequest collectFilesRequest)
      throws Exception {
    return universeHandler.createFileCollection(request, cUUID, uniUUID, collectFilesRequest);
  }

  // Override Http method to stream binary file to client (like detachUniverseHttp)
  @Override
  public Result downloadFileCollectionHttp(
      Request request, UUID cUUID, UUID uniUUID, UUID collectionUUID, Boolean cleanupDbNodesAfter)
      throws Exception {
    InputStream is =
        universeHandler.downloadFileCollection(
            request, cUUID, uniUUID, collectionUUID, cleanupDbNodesAfter);
    String filename = universeHandler.getFileCollectionFileName(collectionUUID);
    return ok(is)
        .withHeader("Content-Disposition", "attachment; filename=" + filename)
        .as("application/gzip");
  }

  @Override
  public InputStream downloadFileCollection(
      Request request, UUID cUUID, UUID uniUUID, UUID collectionUUID, Boolean cleanupDbNodesAfter)
      throws Exception {
    return universeHandler.downloadFileCollection(
        request, cUUID, uniUUID, collectionUUID, cleanupDbNodesAfter);
  }

  @Override
  public CleanupCollectionInfo deleteFileCollection(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UUID collectionUUID,
      Boolean deleteFromDbNodes,
      Boolean deleteFromYba)
      throws Exception {
    // Default: delete from DB nodes = true, delete from YBA = false
    boolean dbNodes = deleteFromDbNodes == null || deleteFromDbNodes;
    boolean yba = deleteFromYba != null && deleteFromYba;

    int nodesCleaned =
        universeHandler.deleteFileCollection(request, cUUID, uniUUID, collectionUUID, dbNodes, yba);

    String message =
        String.format(
            "File collection deleted (DB nodes: %s, YBA local: %s)",
            dbNodes ? "yes" : "no", yba ? "yes" : "no");

    return new CleanupCollectionInfo()
        .collectionUuid(collectionUUID)
        .nodesCleaned(nodesCleaned)
        .message(message);
  }

  @Override
  public YBATask resizeNodes(
      Request request, UUID cUUID, UUID uniUUID, UniverseResizeNodes spec, Boolean runOnlyPrechecks)
      throws Exception {
    return universeUpgradeHandler.resizeNodes(request, cUUID, uniUUID, spec, runOnlyPrechecks);
  }

  @Override
  public YBATask updateProxyConfig(
      Request request, UUID cUUID, UUID uniUUID, UniverseUpdateProxyConfig spec) throws Exception {
    return universeUpgradeHandler.updateProxyConfig(request, cUUID, uniUUID, spec);
  }
}

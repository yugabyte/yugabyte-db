package org.yb.client;

import com.google.protobuf.Message;
import com.google.protobuf.ByteString;
import io.netty.buffer.ByteBuf;
import java.io.UnsupportedEncodingException;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.yb.WireProtocol.AppStatusPB;
import org.yb.annotations.InterfaceAudience;
import org.yb.master.MasterBackupOuterClass;
import org.yb.master.MasterBackupOuterClass.ListSnapshotRestorationsRequestPB;
import org.yb.master.MasterBackupOuterClass.ListSnapshotRestorationsResponsePB;
import org.yb.master.MasterBackupOuterClass.RestorationInfoPB;
import org.yb.master.MasterTypes;
import org.yb.util.CommonUtil;
import org.yb.util.Pair;
import org.yb.util.SnapshotUtil;

@InterfaceAudience.Public
public class ListSnapshotRestorationsRequest extends YRpc<ListSnapshotRestorationsResponse> {

    private UUID restorationUUID;

    ListSnapshotRestorationsRequest(YBTable table, UUID restorationUUID) {
        super(table);
        this.restorationUUID = restorationUUID;
    }

    @Override
    ByteBuf serialize(Message header) {
        assert header.isInitialized();
        final ListSnapshotRestorationsRequestPB.Builder builder =
                ListSnapshotRestorationsRequestPB.newBuilder();
        if (restorationUUID != null) {
            builder.setRestorationId(CommonUtil.convertToByteString(restorationUUID));
        }
        return toChannelBuffer(header, builder.build());
    }

    @Override
    String serviceName() { return MASTER_BACKUP_SERVICE_NAME; }

    @Override
    String method() {
        return "ListSnapshotRestorations";
    }

    @Override
    Pair<ListSnapshotRestorationsResponse, Object> deserialize(CallResponse callResponse,
                                                   String masterUUID) throws Exception {

        final ListSnapshotRestorationsResponsePB.Builder respBuilder =
                ListSnapshotRestorationsResponsePB.newBuilder();
        readProtobuf(callResponse.getPBMessage(), respBuilder);
        MasterTypes.MasterErrorPB serverError = masterErrorOrNull(respBuilder);
        if (serverError != null) {
            ListSnapshotRestorationsResponse response =
                    new ListSnapshotRestorationsResponse(deadlineTracker.getElapsedMillis(),
                            masterUUID, new ArrayList<>());
            return new Pair<ListSnapshotRestorationsResponse, Object>(response, serverError);
        }

        List<SnapshotRestorationInfo> snapshotRestorationInfoList = new ArrayList<>();
        for (RestorationInfoPB restorationInfo: respBuilder.getRestorationsList()) {
            SnapshotRestorationInfo snapshotRestorationInfo =
                SnapshotUtil.parseSnapshotRestorationInfoPB(restorationInfo);
            snapshotRestorationInfoList.add(snapshotRestorationInfo);
        }

        ListSnapshotRestorationsResponse response =
                new ListSnapshotRestorationsResponse(deadlineTracker.getElapsedMillis(),
                        masterUUID, snapshotRestorationInfoList);
        return new Pair<ListSnapshotRestorationsResponse, Object>(response, null);
    }

    /**
     * ListSnapshotRestorationsResponsePB reports failures in {@code status}, not in a
     * MasterErrorPB, so TabletClient cannot see them unless they are converted here. The
     * leader-check codes are the ones TabletClient already treats as "not the leader" for tablet
     * servers, plus LEADER_NOT_READY_TO_SERVE, which the master's other RPCs also report as
     * NOT_THE_LEADER. TabletClient still retries SERVICE_UNAVAILABLE, e.g. while the catalog is
     * being restored.
     */
    private static MasterTypes.MasterErrorPB masterErrorOrNull(
            ListSnapshotRestorationsResponsePB.Builder respBuilder) {
        if (!respBuilder.hasStatus()
                || respBuilder.getStatus().getCode() == AppStatusPB.ErrorCode.OK) {
            return null;
        }
        AppStatusPB status = respBuilder.getStatus();
        MasterTypes.MasterErrorPB.Code code;
        switch (status.getCode()) {
            case ILLEGAL_STATE:
            case LEADER_NOT_READY_TO_SERVE:
            case LEADER_HAS_NO_LEASE:
            case ABORTED:
                code = MasterTypes.MasterErrorPB.Code.NOT_THE_LEADER;
                break;
            default:
                code = MasterTypes.MasterErrorPB.Code.UNKNOWN_ERROR;
        }
        return MasterTypes.MasterErrorPB.newBuilder().setCode(code).setStatus(status).build();
    }


}

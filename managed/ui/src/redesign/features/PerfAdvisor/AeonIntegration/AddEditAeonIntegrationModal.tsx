import { Box, FormHelperText } from '@material-ui/core';
import { useEffect, useRef } from 'react';
import { FormProvider, useForm, useWatch } from 'react-hook-form';
import { useTranslation } from 'react-i18next';
import { useQueryClient } from 'react-query';
import { toast } from 'react-toastify';
import { YBInputField, YBLabel, YBModal, YBPasswordField } from '../../../components';
import {
  getListAeonIntegrationsQueryKey,
  useCreateAeonIntegration,
  useEditAeonIntegration
} from '../../../../v2/api/aeon-integration/aeon-integration';
import { createErrorMessage } from '../../universe/universe-form/utils/helpers';
import {
  AeonIntegration,
  AeonIntegrationSpec
} from '../../../../v2/api/yugabyteDBAnywhereV2APIs.schemas';

interface AddEditAeonIntegrationModalProps {
  open: boolean;
  /** The integration being edited, or null when adding one. */
  integration: AeonIntegration | null;
  onClose: () => void;
}

interface FormValues {
  name: string;
  ybmUrl: string;
  serviceKey: string;
  ingestUrl: string;
}

const I18N = 'clusterDetail.aeonIntegration';

/** The server names fields in camelCase, as the form does. */
const FORM_FIELDS: Record<keyof FormValues, true> = {
  name: true,
  ybmUrl: true,
  serviceKey: true,
  ingestUrl: true
};

/** YugabyteDB Aeon's ingest endpoint for a YBM URL, as AeonIntegrationService.defaultIngestUrl. */
const derivedIngestUrl = (ybmUrl: string): string | null => {
  try {
    const host = new URL(ybmUrl.trim()).hostname;
    return host.includes('.') ? `https://ingest.${host}` : null;
  } catch {
    return null;
  }
};

export const AddEditAeonIntegrationModal = ({
  open,
  integration,
  onClose
}: AddEditAeonIntegrationModalProps) => {
  const { t } = useTranslation();
  const queryClient = useQueryClient();
  const integrationUuid = integration?.info?.uuid;
  const isEdit = !!integrationUuid;

  const initialYbmUrl = integration?.spec?.ybm_url ?? 'https://cloud.yugabyte.com';
  const formMethods = useForm<FormValues>({
    defaultValues: {
      name: integration?.spec?.name ?? '',
      ybmUrl: initialYbmUrl,
      // Never returned; on an edit an empty value keeps the stored key.
      serviceKey: '',
      ingestUrl: integration?.spec?.ingest_url ?? derivedIngestUrl(initialYbmUrl) ?? ''
    },
    mode: 'onChange',
    reValidateMode: 'onChange'
  });
  const { control, handleSubmit, setError, getValues, setValue } = formMethods;
  const ybmUrl = useWatch({ control, name: 'ybmUrl' });
  const derived = derivedIngestUrl(ybmUrl ?? '');

  // The ingest URL follows the YugabyteDB Aeon URL for as long as it is the one derived from it
  // (or empty): the user pastes one URL, and a URL they typed in themselves is left alone.
  const lastDerived = useRef(derivedIngestUrl(initialYbmUrl));
  useEffect(() => {
    const current = getValues('ingestUrl');
    if (!current || current === lastDerived.current) {
      setValue('ingestUrl', derived ?? '', { shouldValidate: true });
    }
    lastDerived.current = derived;
  }, [derived, getValues, setValue]);

  const onSuccess = () => {
    queryClient.invalidateQueries(getListAeonIntegrationsQueryKey());
    toast.success(isEdit ? t(`${I18N}.updated`) : t(`${I18N}.created`));
    onClose();
  };

  const onError = (e: any) => {
    // Most failures name a field: a service key YugabyteDB Aeon refused, a URL it cannot be reached
    // on, or a name another integration has.
    const structuredError = e?.response?.data?.error;
    if (structuredError && typeof structuredError === 'object') {
      Object.entries(structuredError).forEach(([field, messages]) => {
        if (field in FORM_FIELDS) {
          setError(field as keyof FormValues, {
            type: 'server',
            message: Array.isArray(messages) ? messages.join(', ') : String(messages)
          });
        }
      });
    }
    toast.error(createErrorMessage(e) ?? t(`${I18N}.saveFailed`));
  };

  const createIntegration = useCreateAeonIntegration({ mutation: { onSuccess, onError } });
  const editIntegration = useEditAeonIntegration({ mutation: { onSuccess, onError } });

  const handleFormSubmit = handleSubmit((values) => {
    const spec: AeonIntegrationSpec = {
      name: values.name.trim(),
      ybm_url: values.ybmUrl.trim(),
      ingest_url: values.ingestUrl.trim() || undefined,
      service_key: values.serviceKey.trim() || undefined
    };
    if (isEdit) {
      editIntegration.mutate({ aiUUID: integrationUuid!, data: spec });
    } else {
      createIntegration.mutate({ data: spec });
    }
  });

  const required = { required: t(`${I18N}.fieldRequired`) };
  const isSubmitting = createIntegration.isLoading || editIntegration.isLoading;

  return (
    <YBModal
      open={open}
      onClose={onClose}
      title={isEdit ? t(`${I18N}.editTitle`) : t(`${I18N}.addTitle`)}
      onSubmit={handleFormSubmit}
      cancelLabel={t('common.cancel')}
      submitLabel={isEdit ? t('common.applyChanges') : t('common.add')}
      isSubmitting={isSubmitting}
      size="md"
      titleSeparator
      enableBackdropDismiss
      submitTestId="AddEditAeonIntegrationModal-Submit"
      cancelTestId="AddEditAeonIntegrationModal-Cancel"
    >
      <FormProvider {...formMethods}>
        <Box
          display="flex"
          flexDirection="column"
          gridGap={16}
          pt={2}
          pb={2}
          data-testid="AddEditAeonIntegrationModal-Container"
        >
          <Box display="flex" flexDirection="row" alignItems="center">
            <YBLabel width="220px" dataTestId="AeonIntegration-Name-Label">
              {t(`${I18N}.name`)}
            </YBLabel>
            <Box flex={1}>
              <YBInputField control={control} name="name" fullWidth rules={required} />
            </Box>
          </Box>

          <Box display="flex" flexDirection="row" alignItems="center">
            <YBLabel width="220px" dataTestId="AeonIntegration-YbmUrl-Label">
              {t(`${I18N}.ybmUrl`)}
            </YBLabel>
            <Box flex={1}>
              <YBInputField
                control={control}
                name="ybmUrl"
                fullWidth
                placeholder="https://cloud.yugabyte.com"
                rules={required}
              />
            </Box>
          </Box>

          <Box display="flex" flexDirection="row" alignItems="center">
            <YBLabel width="220px" dataTestId="AeonIntegration-ServiceKey-Label">
              {t(`${I18N}.serviceKey`)}
            </YBLabel>
            <Box flex={1}>
              <YBPasswordField
                control={control}
                name="serviceKey"
                fullWidth
                rules={isEdit ? undefined : required}
              />
              {/* YBPasswordField shows helper text only for an error, so the hint is rendered here,
                  styled like the other fields' helper text. */}
              <FormHelperText>
                {isEdit ? t(`${I18N}.serviceKeyKeepHelp`) : t(`${I18N}.serviceKeyHelp`)}
              </FormHelperText>
            </Box>
          </Box>

          <Box display="flex" flexDirection="row" alignItems="center">
            <YBLabel width="220px" dataTestId="AeonIntegration-IngestUrl-Label">
              {t(`${I18N}.ingestUrl`)}
            </YBLabel>
            <Box flex={1}>
              <YBInputField
                control={control}
                name="ingestUrl"
                fullWidth
                rules={required}
                placeholder={derived ?? ''}
                helperText={t(`${I18N}.ingestUrlHelp`)}
              />
            </Box>
          </Box>
        </Box>
      </FormProvider>
    </YBModal>
  );
};

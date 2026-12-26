import { Fragment, ReactNode, useState } from 'react';
import { Trans, useTranslation } from 'react-i18next';
import { mui, YBCheckbox, YBTag, YBTooltip } from '@yugabyte-ui-library/core';

import { formatBytes } from '@app/utils/Formatters';
import InfoSmallIcon from '@app/redesign/assets/approved/info-small.svg';

import { SupportBundleCategoryDef, SupportBundleComponentDef } from '../model/categories';

const { styled, Box, Typography, useTheme } = mui;

const Row = styled(Box)(({ theme }) => ({
  display: 'flex',
  flexDirection: 'column',
  gap: theme.spacing(2),
  padding: theme.spacing(2),
  background: theme.palette.common.white,
  '&:not(:last-of-type)': {
    borderBottom: `1px solid ${theme.palette.grey[200]}`
  }
}));

const SensitiveText = styled('span')(({ theme }) => ({
  fontWeight: 600,
  color: theme.palette.warning[700]
}));

const RequiredText = styled('span')({
  fontWeight: 600
});

const ExcludedText = styled('span')(({ theme }) => ({
  color: theme.palette.grey[500]
}));

const SensitiveTag = styled('span')({
  display: 'inline-flex',
  verticalAlign: 'middle'
});

/**
 * Lines the checkbox up with the category title rather than the middle of a multi-line label,
 * and stops a long label from squeezing the checkbox, which shifted it sideways row to row.
 */
const CheckboxLabel = styled(Box)({
  '& .yb-MuiFormControlLabel-root': {
    alignItems: 'flex-start'
  },
  '& .yb-MuiCheckbox-root': {
    flexShrink: 0,
    marginTop: 2
  }
});

interface CategoryRowProps {
  category: SupportBundleCategoryDef;
  checked: boolean;
  disabled?: boolean;
  /** Undefined while there is no estimate for this category. */
  sizeBytes?: number;
  onToggle?: (checked: boolean) => void;
  dataTestId: string;
  children?: ReactNode;
}

export const CategoryRow = ({
  category,
  checked,
  disabled,
  sizeBytes,
  onToggle,
  dataTestId,
  children
}: CategoryRowProps) => {
  const { t } = useTranslation('translation', { keyPrefix: 'universeActions.supportBundleV2' });
  const theme = useTheme();
  const [isRequiredTooltipOpen, setIsRequiredTooltipOpen] = useState(false);
  const requiredNames = category.components
    .filter((def) => def.alwaysIncluded)
    .map((def) => t(`component.${def.i18nKey}`));
  const hasRequired = requiredNames.length > 0;
  // Required components are collected even when the category is unchecked, so unchecking only
  // goes as far as partly checked.
  const isPartial = hasRequired && !checked;
  const hasSize = (checked || isPartial) && sizeBytes !== undefined;
  const sensitiveComponent = category.components.find((def) => def.sensitive);
  const requiredTooltipHandlers = hasRequired
    ? {
        onMouseEnter: () => setIsRequiredTooltipOpen(true),
        onMouseLeave: () => setIsRequiredTooltipOpen(false)
      }
    : {};

  const renderComponentName = (def: SupportBundleComponentDef) => {
    const name = t(`component.${def.i18nKey}`);
    if (def.alwaysIncluded) {
      return <RequiredText>{t('create.requiredComponent', { component: name })}</RequiredText>;
    }
    if (def.sensitive && !isPartial) {
      return <SensitiveText>{name}</SensitiveText>;
    }
    return isPartial ? <ExcludedText>{name}</ExcludedText> : name;
  };

  // The tag sits inline after the last component, as in the design, so it wraps with the text.
  const description = (
    <Typography component="div" variant="subtitle1" color="grey.700">
      {category.components.map((def, index) => (
        <Fragment key={def.component}>
          {index > 0 && ' \u00b7 '}
          {renderComponentName(def)}
        </Fragment>
      ))}
      {sensitiveComponent && ' '}
      {sensitiveComponent && (
        <YBTooltip
          title={
            <Typography variant="subtitle1" whiteSpace="pre-line">
              <Trans
                t={t}
                i18nKey={`sensitiveTooltip.${sensitiveComponent.i18nKey}`}
                components={{ bold: <Box component="span" fontWeight={600} /> }}
              />
            </Typography>
          }
        >
          <SensitiveTag data-testid={`${dataTestId}-Sensitive`}>
            <YBTag
              size="small"
              color="warning"
              endIcon={<InfoSmallIcon />}
              customSx={{
                backgroundColor: theme.palette.warning[100],
                color: theme.palette.warning[900]
              }}
            >
              {t('create.sensitive')}
            </YBTag>
          </SensitiveTag>
        </YBTooltip>
      )}
    </Typography>
  );

  return (
    <Row data-testid={dataTestId}>
      <Box display="flex" alignItems="center" gap={2}>
        <CheckboxLabel flex={1} minWidth={0}>
          <YBCheckbox
            checked={checked}
            indeterminate={isPartial}
            disabled={disabled}
            {...requiredTooltipHandlers}
            onChange={(event) => onToggle?.(event.target.checked)}
            dataTestId={`${dataTestId}-Checkbox`}
            label={
              <Box display="flex" flexDirection="column" gap={0.5}>
                <YBTooltip
                  open={isRequiredTooltipOpen}
                  title={
                    hasRequired
                      ? t('create.requiredTooltip', {
                          count: requiredNames.length,
                          components: requiredNames.slice(0, -1).join(', '),
                          lastComponent: requiredNames[requiredNames.length - 1]
                        })
                      : ''
                  }
                >
                  <Typography
                    variant="body1"
                    lineHeight="20px"
                    color="text.primary"
                    alignSelf="flex-start"
                    {...requiredTooltipHandlers}
                  >
                    {t(`category.${category.id}`)}
                  </Typography>
                </YBTooltip>
                {description}
              </Box>
            }
          />
        </CheckboxLabel>
        <Box flexShrink={0} data-testid={`${dataTestId}-Size`}>
          <YBTag size="small" variant="light" color={hasSize ? 'primary' : undefined}>
            {hasSize ? formatBytes(sizeBytes) : '-'}
          </YBTag>
        </Box>
      </Box>
      {children}
    </Row>
  );
};

import { makeStyles, Typography } from '@material-ui/core';
import { Trans, useTranslation } from 'react-i18next';

import { YBBanner, YBBannerVariant } from '../../common/descriptors';
import { DOCS_URL_XCLUSTER_AUTOMATIC_DDL_MODE_LIMITATIONS } from './constants';

interface AutomaticDdlModePrerequisitesBannerProps {
  className?: string;
}

const useStyles = makeStyles((theme) => ({
  // The banner is several lines tall, so the icon stays next to the title instead of the middle.
  icon: {
    alignSelf: 'flex-start',
    marginTop: theme.spacing(0.25)
  },
  prerequisiteList: {
    margin: theme.spacing(1, 0),
    paddingLeft: theme.spacing(2.5),

    listStyleType: 'disc',
    '& li:not(:last-child)': {
      marginBottom: theme.spacing(0.5)
    }
  },
  link: {
    textDecoration: 'underline'
  }
}));

const TRANSLATION_KEY_PREFIX = 'clusterDetail.disasterRecovery.automaticDdlModePrerequisites';

/**
 * The prerequisites in the order they are listed. Each one is a key under
 * `${TRANSLATION_KEY_PREFIX}.prerequisite`.
 */
const PREREQUISITES = [
  'globalObjects',
  'extensions',
  'universeConfiguration',
  'schemaChanges'
] as const;

/**
 * Warns the user about what xCluster DR in automatic DDL mode needs from the participating
 * universes before the replication is set up with a DR replica.
 *
 * The backend verifies the global objects part when the DR config is created or its DR replica is
 * replaced (`XClusterGlobalObjectsPrecheck`); the rest cannot be verified and is advice only.
 */
export const AutomaticDdlModePrerequisitesBanner = ({
  className
}: AutomaticDdlModePrerequisitesBannerProps) => {
  const classes = useStyles();
  const { t } = useTranslation('translation', { keyPrefix: TRANSLATION_KEY_PREFIX });

  return (
    <YBBanner variant={YBBannerVariant.WARNING} className={className} iconClassName={classes.icon}>
      <Typography variant="body1">{t('title')}</Typography>
      <ul className={classes.prerequisiteList}>
        {PREREQUISITES.map((prerequisite) => (
          <li key={prerequisite}>
            <Typography variant="body2">
              <Trans
                i18nKey={`${TRANSLATION_KEY_PREFIX}.prerequisite.${prerequisite}`}
                components={{ bold: <b /> }}
              />
            </Typography>
          </li>
        ))}
      </ul>
      <Typography variant="body2">
        <a
          className={classes.link}
          href={DOCS_URL_XCLUSTER_AUTOMATIC_DDL_MODE_LIMITATIONS}
          target="_blank"
          rel="noopener noreferrer"
        >
          {t('learnMore')}
        </a>
      </Typography>
    </YBBanner>
  );
};

// Copyright YugabyteDB, Inc.

import { FC, ReactNode } from 'react';
import { makeStyles } from '@material-ui/core';

const useStyles = makeStyles({
  meta: { display: 'flex', flexDirection: 'column', gap: 4 },
  label: {
    fontSize: 11.5,
    fontWeight: 500,
    lineHeight: '16px',
    color: '#6D7C88',
    textTransform: 'uppercase'
  },
  value: {
    fontSize: 13,
    lineHeight: '16px',
    color: '#0B1117',
    display: 'flex',
    alignItems: 'center',
    gap: 4,
    minHeight: 24
  },
  tag: {
    border: '1px solid #D7DEE4',
    borderRadius: 4,
    padding: '2px 6px',
    fontSize: 11.5,
    lineHeight: '16px',
    color: '#0B1117',
    background: '#fff',
    whiteSpace: 'nowrap'
  },
  tags: { display: 'flex', gap: 8, alignItems: 'center', height: 24 }
});

export const Metadata: FC<{ label: ReactNode; children: ReactNode }> = ({ label, children }) => {
  const classes = useStyles();
  return (
    <div className={classes.meta}>
      <div className={classes.label}>{label}</div>
      <div className={classes.value}>{children}</div>
    </div>
  );
};

export const TagList: FC<{ label: string; tags: string[] }> = ({ label, tags }) => {
  const classes = useStyles();
  return (
    <div className={classes.meta}>
      <div className={classes.label}>{label}</div>
      <div className={classes.tags}>
        {tags.map((t) => (
          <span key={t} className={classes.tag}>
            {t}
          </span>
        ))}
      </div>
    </div>
  );
};

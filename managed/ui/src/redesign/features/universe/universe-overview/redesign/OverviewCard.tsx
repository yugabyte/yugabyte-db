// Copyright YugabyteDB, Inc.

import { FC, ReactNode } from 'react';
import { Link } from 'react-router';
import { makeStyles } from '@material-ui/core';
import ArrowIcon from '../../../../assets/overview/right-arrow.svg';

const useStyles = makeStyles({
  card: {
    flex: 1,
    minWidth: 1,
    display: 'flex',
    flexDirection: 'column',
    background: '#fff',
    border: '1px solid #E9EEF2',
    borderRadius: 8,
    overflow: 'hidden'
  },
  title: {
    height: 52,
    padding: '10px 24px',
    display: 'flex',
    alignItems: 'center',
    fontSize: 15,
    fontWeight: 600,
    lineHeight: '20px',
    color: '#0B1117'
  },
  body: { flex: 1, display: 'flex', flexDirection: 'column', gap: 16, padding: '8px 24px 16px' },
  drill: { display: 'flex', justifyContent: 'flex-end' },
  drillLink: {
    display: 'flex',
    alignItems: 'center',
    gap: 6,
    padding: '4px 10px 4px 6px',
    fontSize: 11.5,
    fontWeight: 600,
    lineHeight: '16px',
    color: '#2B59C3',
    '&:hover, &:focus': { color: '#2B59C3', textDecoration: 'none' },
    '& svg': { width: 16, height: 16 }
  }
});

export const DrillLink: FC<{ to: string; children: ReactNode }> = ({ to, children }) => {
  const classes = useStyles();
  return (
    <div className={classes.drill}>
      <Link className={classes.drillLink} to={to}>
        {children}
        <ArrowIcon />
      </Link>
    </div>
  );
};

interface Props {
  title?: string;
  children: ReactNode;
  bodyless?: boolean;
  className?: string;
}

// Shared card shell: titled card with a padded body. `bodyless` lets the child own the layout.
export const OverviewCard: FC<Props> = ({ title, children, bodyless, className }) => {
  const classes = useStyles();
  return (
    <div className={`${classes.card} ${className ?? ''}`}>
      {title && <div className={classes.title}>{title}</div>}
      {bodyless ? children : <div className={classes.body}>{children}</div>}
    </div>
  );
};

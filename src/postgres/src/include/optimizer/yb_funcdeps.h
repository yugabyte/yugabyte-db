/*-------------------------------------------------------------------------
 *
 * yb_funcdeps.h
 *	  Functional dependencies between the expressions of a relation
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License.  You may obtain a copy
 * of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *	  src/include/optimizer/yb_funcdeps.h
 *
 *-------------------------------------------------------------------------
 */
#pragma once

#include "postgres.h"

#include "nodes/pathnodes.h"
#include "nodes/pg_list.h"

/*
 * YbFuncDep
 *	  An expression of a relation that is computed from other columns of the
 *	  same row.
 *
 * The EC fields are valid when ecs_resolved is set.  They are resolved for a
 * base relation once the ECs are final (root->ec_merging_done).  An EC field
 * is NULL when no EC has the expression as a member.
 */
typedef struct YbFuncDep
{
	Index		relid;			/* relation of all the expressions */
	Node	   *dependent;		/* generated column Var, or index expression */
	Node	   *function;		/* computes dependent from the determinants */
	List	   *determinants;	/* distinct Vars of the relation in function */
	int			domain_size;	/* dependent is one of 0 .. domain_size - 1.
								 * 0 if the values are not known. */

	bool		ecs_resolved;
	EquivalenceClass *dependent_ec;
	List	   *determinant_ecs;	/* parallel to determinants */
} YbFuncDep;

/* Answer to "do the kept clauses imply this clause?" */
typedef enum YbImplication
{
	YB_CLAUSE_NOT_IMPLIED,		/* cannot tell, or the clause adds a bound */
	YB_CLAUSE_IMPLIED,			/* true for every row the kept clauses allow */
	YB_CLAUSE_REFUTED			/* false for every such row */
} YbImplication;

extern PGDLLIMPORT bool yb_enable_implied_clause_detection;

extern YbFuncDep *yb_find_func_dep(PlannerInfo *root, RelOptInfo *rel,
								   AttrNumber attnum, Node *expr);
extern Node *yb_func_dep_value(PlannerInfo *root, YbFuncDep *fd, List *kept,
							   Node *self, bool for_estimate, bool *all_const);
extern YbImplication yb_clause_implied_by(PlannerInfo *root, Node *node,
										  List *kept);
extern bool yb_equality_pins_dependent(PlannerInfo *root, Node *node,
									   Node *dependent, List *kept);
extern List *yb_remove_implied_clauses(PlannerInfo *root, List *clauses,
									   List *context, bool *refuted);

struct Dispatch {
    uint groups;
    uint firstGroup;
};

uint groupIndex(Dispatch grid) {
    return grid.firstGroup + gl_WorkGroupID.x;
}

uint invocationIndex(Dispatch grid) {
    return groupIndex(grid) * gl_WorkGroupSize.x + gl_LocalInvocationIndex;
}
